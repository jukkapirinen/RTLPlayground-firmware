/*
 * Driver for the Hasivo HS104PTI / HS104PBI 4-port I2C PoE PSE controller
 * (and optional Hasivo STC8 per-port PoE LED MCU at 0x4d on the same I2C bus).
 *
 * This code is in the Public Domain.
 *
 * Hardware (verified against OEM Hasivo RTL8372 V1.9.1 firmware on
 * POEPlus S604GTP-2SX-SL / Hasivo RTL-4GT-2S+ V1.04 + HS-4Port-2021 V1.01
 * and the OpenWrt hasivo_hs104 PSE driver):
 *   - Standalone PSE silicon: requires NO volatile firmware upload at boot.
 *   - Talks over the RTL837x hardware I2C master on machine.poe.i2c
 *     (GPIO46 SCL0 / GPIO47 SDA0 on RTL-4GT-2S+ V1.04), single-byte transfers.
 *   - 7-bit I2C address: 0x0d (addr0 = ports 1-4; optional addr1 = ports 5-8).
 *   - Register map:
 *       0x01      PW_STATUS    bitmask 0x08 >> ch (1 = delivering power)
 *       0x02..03  INPUT_V      16-bit BE (& 0x3fff), 10 mV/LSB (shared)
 *       0x04..0b  PORT0..3_I   16-bit BE (& 0x3fff), 1 mA/LSB (2 bytes/port)
 *       0x0c      DEVID        0x91
 *       0x0d..10  PORT0..3_CLS 8-bit PD class (0..8: 0-3 AF, 4 AT, 5-7 HiPoE, 8 BT)
 *       0x14      PW_EN        bitmask 0x08 >> ch; MUST OR 0x40 (EXECUTE) on write
 *       0x19      PROTOCOL     2 bits/port, shift (3 - ch)*2 (0=BT,1=HiPoE,2=AT,3=AF)
 *       0x1d..1e  TOTAL_POWER  16-bit BE (& 0x3fff), 10 mW/LSB
 *       0x1f      PORT_RESET   write 0x40 | (0x08 >> ch)
 *       0x21..28  PORT0..3_PWR 16-bit BE (& 0x3fff), 10 mW/LSB (2 bytes/port)
 *   - Optional Hasivo STC8 PoE LED MCU (machine.poe.led_addr = 0x4d):
 *       reg 0x01: write 0x40 | mask (bit 0x08 >> ch lights port ch's PoE LED).
 *
 * All state lives in __xdata to avoid exhausting the 8051 internal-RAM overlay.
 */

#include <stdint.h>
#include "rtl837x_common.h"
#include "rtl837x_sfr.h"
#include "rtl837x_regs.h"
#include "rtl837x_port.h"
#include "machine.h"
#include "poe.h"

#pragma codeseg BANK4
#pragma constseg BANK4

#ifdef POE_CHIP_HS104

extern __xdata uint8_t sfr_data[4];
extern __code const struct machine machine;

/* HS104PTI / HS104PBI register definitions */
#define HS104_REG_PW_STATUS	0x01
#define HS104_REG_INPUT_V	0x02
#define HS104_REG_PORT0_I	0x04
#define HS104_REG_DEVID		0x0c
#define   HS104_DEVICE_ID	0x91
#define HS104_REG_PORT0_CLASS	0x0d
#define HS104_REG_PW_EN		0x14
#define   HS104_EXECUTE		0x40
#define HS104_REG_PROTOCOL	0x19
#define HS104_REG_TOTAL_POWER	0x1d
#define HS104_REG_PORT_RESET	0x1f
#define HS104_REG_PORT0_POWER	0x21

/* Optional STC8 PoE LED MCU register */
#define STC8_REG_LED		0x01
#define STC8_EXECUTE		0x40

#define HS104_PORT_BIT(ch)	((uint8_t)(0x08 >> (ch)))

#define POE_SAMPLE_SECS		10
#define POE_WD_MAX_MIN		40	// 40 min * 6 samples/min fits uint8_t
#define POE_WD_OFF_SECS		3

/* Interface globals (poe.h) */
__xdata uint8_t  poe_port_num;
__xdata uint8_t  poe_st_admin;
__xdata uint8_t  poe_st_on;
__xdata uint8_t  poe_st_class;
__xdata uint8_t  poe_st_volt;
__xdata uint16_t poe_st_ma;
__xdata uint8_t  poe_poll_enabled = 0;

/* Driver state (all __xdata to keep 8051 OSEG small) */
static __xdata uint8_t  hs_up;		// 1 once HS104 DEVID 0x91 verified
static __xdata uint8_t  hs_admin = 0xff;// per-port admin bitmask (bit n = port n)
static __xdata uint8_t  hs_live;	// 1 after startup config ran (poe_apply)
static __xdata uint16_t hs_budget;	// runtime power budget in W (default machine.poe.budget_w)
static __xdata uint8_t  hs_proto[8];	// desired protocol per port (0..3, 0xff = keep HW)
static __xdata uint8_t  hs_st_proto;	// last read HW protocol for poe_port_num (0..3, 0xff = n/a)
static __xdata uint8_t  hs_prev_on;	// bitmask of ports delivering at last tick
static __xdata uint8_t  hs_led_last = 0xff; // cached STC8 LED nibble (0xff = unsynced)
static __xdata uint8_t  hs_led_ok;	// 1 if STC8 LED MCU ACKed last write
static __xdata uint8_t  hs_secs;
static __xdata uint8_t  hs_v2;		// last port voltage in 0.5 V units
static __xdata uint32_t hs_energy[8];	// per port, in units of mW x 10 s
static __xdata uint8_t  hs_wd_min[8];	// watchdog threshold per port (minutes)
static __xdata uint8_t  hs_wd_mode;	// bitmask: 0 = link, 1 = rx (no RX packets)
static __xdata uint8_t  hs_wd_rx_init;	// bitmask: 1 once hs_wd_rx_prev[n] is valid
static __xdata uint32_t hs_wd_rx_prev[8]; // last sampled RX packet count (low 32 bits)
static __xdata uint32_t hs_rx_cur;
static __xdata uint8_t  hs_wd_cnt[8];	// samples powered without link/RX
static __xdata uint8_t  hs_wd_pending;	// ports turned off by watchdog awaiting re-enable
static __xdata uint8_t  hs_wd_wait;	// seconds since watchdog disabled them
static __xdata int8_t   hs_lport;
static __xdata uint8_t  hs_devid[2];	// last read DEVID for addr0 / addr1

/* I2C & formatting scratch */
static __xdata uint8_t  hs_dev;
static __xdata uint8_t  hs_reg;
static __xdata uint8_t  hs_val;
static __xdata uint8_t  hs_hi;
static __xdata uint8_t  hs_lo;
static __xdata uint16_t hs_u16;
static __xdata uint16_t hs_wait;
static __xdata uint8_t  hs_n;
static __xdata uint8_t  hs_local;
static __xdata uint8_t  hs_bit;
static __xdata uint8_t  hs_set;
static __xdata uint8_t  hs_c;
static __xdata uint8_t  hs_k;
static __xdata uint8_t  hs_mask;
static __xdata uint8_t  hs_shift;
static __xdata uint8_t  hs_dig[10];
static __xdata uint32_t hs_calc;

extern __xdata uint8_t outbuf[TCP_OUTBUF_SIZE];
extern __xdata uint16_t slen;
void char_to_html(char c);
void str_code_to_html(__code const char *s);

/* ---------------- Hardware I2C on machine.poe.i2c ---------------- */

/* Ensure PIN_MUX_1 routes machine.poe.i2c pins to the hardware I2C master. */
static void hs104_i2c_pinmux(void)
{
	hs_hi = (uint8_t)((machine.poe.i2c >> RTL837X_REG_I2C_SCL_SHIFT) & RTL837X_REG_I2C_SCL_MASK);
	hs_lo = (uint8_t)((machine.poe.i2c >> RTL837X_REG_I2C_SDA_SHIFT) & RTL837X_REG_I2C_SDA_MASK);

	REG_SET(RTL837X_REG_I2C_MST_IF_CTRL, 0);
	REG_SET(RTL837X_REG_I2C_CTRL2, 0);

	reg_read_m(RTL837X_PIN_MUX_1);
	switch (hs_hi & RTL837X_REG_I2C_SCL_MASK) {
	case 3:
		sfr_mask_data(0, 0x60, 0x40);
		break;
	case 2:
		sfr_mask_data(1, 0x80, 0x80);
		sfr_mask_data(2, 0x01, 0x00);
		break;
	case 1:
		sfr_mask_data(1, 0x18, 0x08);
		break;
	case 0:
		sfr_mask_data(0, 0x80, 0x80);
		sfr_mask_data(1, 0x01, 0x00);
		break;
	}
	switch (hs_lo & RTL837X_REG_I2C_SDA_MASK) {
	case 4:
		sfr_mask_data(3, 0x20, 0x00);
		break;
	case 3:
		sfr_mask_data(0, 0x60, 0x40);
		break;
	case 2:
		sfr_mask_data(2, 0x06, 0x02);
		break;
	case 1:
		sfr_mask_data(1, 0x60, 0x20);
		break;
	case 0:
		sfr_mask_data(1, 0x06, 0x02);
		break;
	}
	reg_write_m(RTL837X_PIN_MUX_1);
}

/* Execute a 1-byte I2C transfer on machine.poe.i2c. Returns 1 on ACK, 0 on NACK/timeout. */
static uint8_t hs104_i2c_go(uint8_t write_flag)
{
	REG_WRITE(RTL837X_REG_I2C_CTRL, 0x00,
		  (uint8_t)(0x1 << (I2C_MEM_ADDR_WIDTH - 16)),
		  (uint8_t)((hs_dev >> 5) | machine.poe.i2c),
		  (uint8_t)(((hs_dev << 3) & 0xff) | write_flag | I2C_CTRL_GO));
	hs_wait = 0;
	do {
		reg_read(RTL837X_REG_I2C_CTRL);
		if (!--hs_wait)
			return 0;
	} while (SFR_DATA_0 & I2C_CTRL_GO);
	if (SFR_DATA_0 & I2C_CTRL_FAIL)
		return 0;
	return 1;
}

/* Read one byte from (hs_dev, hs_reg) into hs_val. Returns 1 on success. */
static uint8_t hs104_read8(void)
{
	REG_WRITE(RTL837X_REG_I2C_IN, 0, 0, 0, hs_reg);
	if (!hs104_i2c_go(0))
		return 0;
	reg_read(RTL837X_REG_I2C_OUT);
	hs_val = SFR_DATA_0;
	return 1;
}

/* Write hs_val to (hs_dev, hs_reg). Returns 1 on success. */
static uint8_t hs104_write8(void)
{
	REG_WRITE(RTL837X_REG_I2C_IN, 0, 0, 0, hs_reg);
	REG_WRITE(RTL837X_REG_I2C_OUT, 0, 0, 0, hs_val);
	return hs104_i2c_go(I2C_CTRL_WRITE);
}

/* Read a 14-bit big-endian telemetry register (hs_reg = MSB, hs_reg+1 = LSB) into hs_u16. */
static uint8_t hs104_read_be14(void)
{
	if (!hs104_read8())
		return 0;
	hs_hi = hs_val;
	hs_reg++;
	if (!hs104_read8())
		return 0;
	hs_lo = hs_val;
	hs_u16 = (((uint16_t)hs_hi << 8) | hs_lo) & 0x3fff;
	return 1;
}

/* Map 0-based front port hs_n -> I2C slave (hs_dev), channel 0..3 (hs_local), bitmask (hs_bit). */
static void port_map(void)
{
	if (hs_n < 4) {
		hs_dev = machine.poe.addr0;
		hs_local = (machine.poe.ch_rev & 0x01) ? (uint8_t)(3 - hs_n) : hs_n;
	} else {
		hs_dev = machine.poe.addr1;
		hs_local = (machine.poe.ch_rev & 0x02) ? (uint8_t)(7 - hs_n) : (uint8_t)(hs_n - 4);
	}
	hs_bit = HS104_PORT_BIT(hs_local);
}

/* Sync the optional Hasivo STC8 per-port PoE LED MCU (reg 0x01 = 0x40 | mask). */
static void hs104_leds_sync(uint8_t mask)
{
	if (!machine.poe.led_addr)
		return;
	mask &= 0x0f;
	if (mask == hs_led_last)
		return;
	hs_dev = machine.poe.led_addr;
	hs_reg = STC8_REG_LED;
	hs_val = (uint8_t)(STC8_EXECUTE | mask);
	if (hs104_write8()) {
		hs_led_last = mask;
		hs_led_ok = 1;
	} else {
		hs_led_ok = 0;
	}
}

/* Update PW_EN on one chip for port hs_n according to hs_set (0=off, 1=on). */
static uint8_t port_admin_hw(void)
{
	port_map();
	if (!hs_dev)
		return 0;
	hs_reg = HS104_REG_PW_EN;
	if (!hs104_read8())
		return 0;
	if (hs_set)
		hs_val = (uint8_t)((hs_val | hs_bit) | HS104_EXECUTE);
	else
		hs_val = (uint8_t)((hs_val & ~hs_bit) | HS104_EXECUTE);
	hs_reg = HS104_REG_PW_EN;
	return hs104_write8();
}

/* Print protocol name (padded to 5 chars when pad != 0 for status table alignment). */
static void hs104_print_proto(uint8_t proto, uint8_t pad)
{
	switch (proto) {
	case POE_PROTO_BT:
		print_string(pad ? "BT   " : "BT");
		break;
	case POE_PROTO_HIPOE:
		print_string("HiPoE");
		break;
	case POE_PROTO_AT:
		print_string(pad ? "AT   " : "AT");
		break;
	case POE_PROTO_AF:
		print_string(pad ? "AF   " : "AF");
		break;
	default:
		print_string(pad ? "-    " : "-");
		break;
	}
}

/* Apply hs_proto[] to HS104_REG_PROTOCOL (0x19), writing only when HW differs.
 * Verified against OEM Hasivo V1.9.1 Bank 13 (v=0xD84C..0xD9E2): 2 bits/port at
 * shift (3 - ch)*2 (masks C0 30 0C 03), written directly with NO 0x40 execute bit. */
static void ports_apply_proto(void)
{
	for (hs_c = 0; hs_c < 2; hs_c++) {
		hs_dev = hs_c ? machine.poe.addr1 : machine.poe.addr0;
		if (!hs_dev)
			break;
		hs_reg = HS104_REG_PROTOCOL;
		if (!hs104_read8())
			continue;
		hs_mask = hs_val;
		for (hs_n = (uint8_t)(hs_c * 4); hs_n < machine.poe.n_ports && hs_n < (uint8_t)((hs_c + 1) * 4); hs_n++) {
			port_map();
			hs_shift = (uint8_t)((3 - hs_local) << 1);
			if (hs_proto[hs_n] <= POE_PROTO_AF) {
				hs_mask = (uint8_t)((hs_mask & (uint8_t)~(0x03 << hs_shift)) |
						    (uint8_t)(hs_proto[hs_n] << hs_shift));
			} else {
				hs_proto[hs_n] = (uint8_t)((hs_val >> hs_shift) & 0x03);
			}
		}
		if (hs_mask != hs_val) {
			hs_dev = hs_c ? machine.poe.addr1 : machine.poe.addr0;
			hs_reg = HS104_REG_PROTOCOL;
			hs_val = hs_mask;
			hs104_write8();
		}
	}
}

/* Apply the hs_admin bitmask to all configured chips, only writing when state differs. */
static void ports_apply_mask(void)
{
	for (hs_c = 0; hs_c < 2; hs_c++) {
		hs_dev = hs_c ? machine.poe.addr1 : machine.poe.addr0;
		if (!hs_dev)
			break;
		hs_mask = 0;
		for (hs_n = (uint8_t)(hs_c * 4); hs_n < machine.poe.n_ports && hs_n < (uint8_t)((hs_c + 1) * 4); hs_n++) {
			port_map();
			if ((hs_admin >> hs_n) & 1)
				hs_mask |= hs_bit;
		}
		hs_dev = hs_c ? machine.poe.addr1 : machine.poe.addr0;
		hs_reg = HS104_REG_PW_EN;
		if (!hs104_read8())
			continue;
		if ((hs_val & 0x0f) != hs_mask) {
			hs_val = (uint8_t)(HS104_EXECUTE | hs_mask);
			hs_reg = HS104_REG_PW_EN;
			hs104_write8();
		}
	}
	print_string("PoE: HS104 ports enabled, mask 0x");
	print_byte(hs_admin);
	write_char('\n');
}

/* Probe HS104 DEVID (0x0c == 0x91) on addr0 (and addr1 if present). */
static uint8_t hs104_probe(void)
{
	hs104_i2c_pinmux();
	hs_devid[0] = 0;
	hs_devid[1] = 0;

	if (!machine.poe.addr0)
		return 0;
	hs_dev = machine.poe.addr0;
	hs_reg = HS104_REG_DEVID;
	if (!hs104_read8() || hs_val != HS104_DEVICE_ID) {
		hs_devid[0] = hs_val;
		return 0;
	}
	hs_devid[0] = hs_val;

	if (machine.poe.addr1) {
		hs_dev = machine.poe.addr1;
		hs_reg = HS104_REG_DEVID;
		if (!hs104_read8() || hs_val != HS104_DEVICE_ID) {
			hs_devid[1] = hs_val;
			return 0;
		}
		hs_devid[1] = hs_val;
	}
	return 1;
}

/* ---------------- Boot lifecycle hooks ---------------- */

/*
 * Early boot hook (right after flash_init): HS104PTI runs standalone without
 * volatile firmware, so we only probe DEVID 0x91 and leave running ports alone
 * (no power-cycle of attached PDs on warm or cold boot).
 */
void poe_hold(void) __banked
{
	if (machine.poe.chip != POE_HS104)
		return;
	hs_up = 0;
	hs_live = 0;
	hs_admin = 0xff;
	hs_budget = machine.poe.budget_w;
	for (hs_n = 0; hs_n < 8; hs_n++) {
		hs_c = (uint8_t)(hs_n >> 2);
		if (hs_n < machine.poe.n_ports && (machine.poe.proto_init & (uint8_t)(1 << hs_c))) {
			hs_shift = (uint8_t)((3 - (hs_n & 3)) << 1);
			hs_proto[hs_n] = (uint8_t)((machine.poe.proto_def[hs_c] >> hs_shift) & 0x03);
		} else {
			hs_proto[hs_n] = 0xff;
		}
	}
	hs_prev_on = 0;
	hs_secs = 0;
	hs_wd_pending = 0;
	hs_wd_wait = 0;
	hs_led_last = 0xff;
	hs_led_ok = 0;
	if (hs104_probe()) {
		hs_up = 1;
		print_string("PoE: HS104 detected (DEVID 0x91)\n");
	} else {
		print_string("PoE: HS104 not answering yet, probe deferred\n");
	}
}

/* Late boot hook (after PHY init): retry probe if poe_hold() could not reach it. */
void poe_bringup(void) __banked
{
	if (machine.poe.chip != POE_HS104 || hs_up)
		return;
	if (hs104_probe()) {
		hs_up = 1;
		print_string("PoE: HS104 detected (DEVID 0x91)\n");
	} else {
		print_string("PoE: HS104 not found (DEVID 0x");
		print_byte(hs_devid[0]);
		print_string(")\n");
	}
}

/* `poe load`: re-probe HS104 and re-apply admin mask (no firmware upload needed). */
void poe_load(void) __banked
{
	if (machine.poe.chip != POE_HS104)
		return;
	hs_up = hs104_probe();
	if (hs_up) {
		print_string("PoE: HS104 ready (standalone, no firmware upload needed)\n");
		if (hs_live) {
			ports_apply_proto();
			ports_apply_mask();
		}
	} else {
		print_string("PoE: HS104 probe failed\n");
	}
}

/* Refresh STC8 PoE LEDs from current HW PW_STATUS masked by admin state. */
static void hs104_refresh_leds(void)
{
	if (!machine.poe.led_addr || !hs_up)
		return;
	hs_mask = 0;
	for (hs_n = 0; hs_n < machine.poe.n_ports && hs_n < 4; hs_n++) {
		port_map();
		if ((hs_admin >> hs_n) & 1)
			hs_mask |= hs_bit;
	}
	hs_dev = machine.poe.addr0;
	hs_reg = HS104_REG_PW_STATUS;
	if (hs104_read8())
		hs104_leds_sync((uint8_t)(hs_val & hs_mask));
}

/* Called once after startup config has executed: enforce saved `poe port N off` lines. */
void poe_apply(void) __banked
{
	hs_live = 1;
	if (machine.poe.chip != POE_HS104)
		return;
	if (!hs_up)
		hs_up = hs104_probe();
	if (!hs_up)
		return;
	ports_apply_proto();
	ports_apply_mask();
	hs104_refresh_leds();
}

/* Host heartbeat: HS104 needs no keepalive; optional poll refreshes LEDs if enabled. */
void poe_heartbeat(void) __banked
{
	if (!hs_up || !poe_poll_enabled)
		return;
	hs104_refresh_leds();
}

/* ---------------- Runtime control & telemetry ---------------- */

void poe_port_set(uint8_t port_num, uint8_t port_on) __banked
{
	if (port_num >= machine.poe.n_ports)
		return;
	if (port_on)
		hs_admin |= (uint8_t)(1 << port_num);
	else
		hs_admin &= (uint8_t)~(1 << port_num);
	if (!hs_live || !hs_up)
		return;
	hs_n = port_num;
	hs_set = port_on;
	port_admin_hw();
	hs104_refresh_leds();
	print_string("PoE: port ");
	itoa(port_num + 1);
	print_string(port_on ? " enabled\n" : " disabled\n");
}

void poe_port_reset(uint8_t port_num) __banked
{
	if (port_num >= machine.poe.n_ports || !hs_live || !hs_up || !((hs_admin >> port_num) & 1)) {
		print_string("PoE: port not enabled\n");
		return;
	}
	hs_n = port_num;
	hs_set = 0;
	port_admin_hw();
	hs104_refresh_leds();
	delay(400);
	hs_n = port_num;
	hs_set = 1;
	port_admin_hw();
	print_string("PoE: port ");
	itoa(port_num + 1);
	print_string(" power-cycled\n");
}

void poe_global_set(uint8_t on) __banked
{
	hs_admin = on ? 0xff : 0x00;
	if (!hs_live || !hs_up)
		return;
	ports_apply_mask();
	hs104_refresh_leds();
	print_string(on ? "PoE: all ports enabled\n" : "PoE: all ports disabled\n");
}

void poe_proto_set(uint8_t port_num, uint8_t proto) __banked
{
	if (port_num >= machine.poe.n_ports || proto > POE_PROTO_AF)
		return;
	hs_proto[port_num] = proto;
	if (!hs_live || !hs_up)
		return;
	hs_n = port_num;
	port_map();
	if (!hs_dev)
		return;
	hs_reg = HS104_REG_PROTOCOL;
	if (hs104_read8()) {
		hs_shift = (uint8_t)((3 - hs_local) << 1);
		hs_val = (uint8_t)((hs_val & (uint8_t)~(0x03 << hs_shift)) |
				   (uint8_t)(proto << hs_shift));
		hs_reg = HS104_REG_PROTOCOL;
		hs104_write8();
	}
	print_string("PoE: port ");
	itoa(port_num + 1);
	print_string(" protocol ");
	hs104_print_proto(proto, 0);
	write_char('\n');
}

void poe_budget_set(uint16_t watts) __banked
{
	if (watts < 1 || watts > 999)
		return;
	hs_budget = watts;
	print_string("PoE: budget set to ");
	itoa_short(hs_budget);
	print_string("W\n");
}

/*
 * Decode one port (poe_port_num, 0-based) into the normalized poe.h globals:
 *   poe_st_admin: PW_EN (0x14) bit (0x08 >> ch)
 *   poe_st_on:    PW_STATUS (0x01) bit (0x08 >> ch)
 *   poe_st_volt:  INPUT_V (0x02..0x03) * 10 mV -> whole V (hs_v2 in 0.5 V units)
 *   poe_st_ma:    PORT_I (0x04 + ch*2) in 1 mA/LSB (fallback from PORT_POWER 0x21 + ch*2 if 0)
 *   poe_st_class: PORT_CLASS (0x0d + ch), 0..8 valid (0-3 AF, 4 AT, 5-7 HiPoE, 8 BT)
 */
void poe_get_port(void) __banked
{
	poe_st_admin = 0;
	poe_st_on = 0;
	poe_st_class = 0xff;
	poe_st_volt = 0;
	hs_v2 = 0;
	poe_st_ma = 0;
	hs_st_proto = 0xff;

	if (!hs_up || poe_port_num >= machine.poe.n_ports)
		return;

	hs_n = poe_port_num;
	port_map();
	if (!hs_dev)
		return;

	hs_reg = HS104_REG_PW_EN;
	if (hs104_read8())
		poe_st_admin = (hs_val & hs_bit) ? 1 : 0;

	hs_reg = HS104_REG_PROTOCOL;
	if (hs104_read8()) {
		hs_shift = (uint8_t)((3 - hs_local) << 1);
		hs_st_proto = (uint8_t)((hs_val >> hs_shift) & 0x03);
	}

	hs_reg = HS104_REG_PW_STATUS;
	if (!hs104_read8())
		return;
	poe_st_on = (hs_val & hs_bit) ? 1 : 0;
	if (!poe_st_on)
		return;

	/* Shared input voltage: 14-bit BE, 10 mV/LSB (rounded to 0.5 V and 1 V) */
	hs_reg = HS104_REG_INPUT_V;
	if (hs104_read_be14()) {
		hs_calc = (hs_u16 + 25U) / 50U;
		hs_v2 = (hs_calc > 255UL) ? 255 : (uint8_t)hs_calc;
		poe_st_volt = (uint8_t)((hs_u16 + 50U) / 100U);
	}

	/* Per-port current: 14-bit BE, 1 mA/LSB */
	hs_reg = (uint8_t)(HS104_REG_PORT0_I + (hs_local << 1));
	if (hs104_read_be14())
		poe_st_ma = hs_u16;

	/* Fallback: if PORT_I reads 0 while delivering, derive mA from PORT_POWER (10 mW/LSB) */
	if (poe_st_ma == 0 && hs_v2 > 0) {
		hs_reg = (uint8_t)(HS104_REG_PORT0_POWER + (hs_local << 1));
		if (hs104_read_be14() && hs_u16 > 0) {
			/* mW = hs_u16 * 10; V = hs_v2 * 0.5 -> mA = (hs_u16 * 20) / hs_v2 */
			poe_st_ma = (uint16_t)(((uint32_t)hs_u16 * 20UL) / hs_v2);
		}
	}

	/* Per-port class: 0..8 (0-3 AF, 4 AT, 5-7 HiPoE, 8 BT) */
	hs_reg = (uint8_t)(HS104_REG_PORT0_CLASS + hs_local);
	if (hs104_read8() && hs_val <= 8)
		poe_st_class = hs_val;
	else
		poe_st_class = 0xff;
}

void poe_status_print(void) __banked
{
	print_string("Port Admin Proto Power Class   V    mA\n");
	for (poe_port_num = 0; poe_port_num < machine.poe.n_ports; poe_port_num++) {
		poe_get_port();
		write_char(' ');
		itoa(poe_port_num + 1);
		print_string("    ");
		print_string(poe_st_admin ? "on " : "off");
		print_string("   ");
		hs104_print_proto(hs_st_proto, 1);
		write_char(' ');
		print_string(poe_st_on ? "yes" : "no ");
		print_string("   ");
		if (poe_st_class == 0xff)
			write_char('-');
		else
			itoa(poe_st_class);
		print_string("    ");
		itoa(poe_st_volt);
		print_string("  ");
		itoa_short(poe_st_ma);
		write_char('\n');
	}
}

void poe_info_print(void) __banked
{
	print_string("PoE: HS104 ");
	print_string(hs_up ? "ready" : "not found");
	print_string(", budget ");
	itoa_short(hs_budget ? hs_budget : machine.poe.budget_w);
	print_string("W, LED MCU ");
	if (!machine.poe.led_addr)
		print_string("none\n");
	else {
		print_string("0x");
		print_byte(machine.poe.led_addr);
		print_string(hs_led_ok ? " ok\n" : " no-ack\n");
	}
	for (hs_c = 0; hs_c < 2; hs_c++) {
		hs_dev = hs_c ? machine.poe.addr1 : machine.poe.addr0;
		if (!hs_dev)
			break;
		print_string("0x");
		print_byte(hs_dev);
		print_string(": id=");
		hs_reg = HS104_REG_DEVID;
		print_byte(hs104_read8() ? hs_val : 0xff);
		print_string(" st=");
		hs_reg = HS104_REG_PW_STATUS;
		print_byte(hs104_read8() ? hs_val : 0xff);
		print_string(" en=");
		hs_reg = HS104_REG_PW_EN;
		print_byte(hs104_read8() ? hs_val : 0xff);
		print_string(" proto=");
		hs_reg = HS104_REG_PROTOCOL;
		print_byte(hs104_read8() ? hs_val : 0xff);
		print_string(" vin=");
		hs_reg = HS104_REG_INPUT_V;
		if (hs104_read_be14())
			itoa_short(hs_u16);
		else
			write_char('-');
		print_string("x10mV pwr=");
		hs_reg = HS104_REG_TOTAL_POWER;
		if (hs104_read_be14())
			itoa_short(hs_u16);
		else
			write_char('-');
		print_string("x10mW\n");
	}
}

/*
 * Once-a-second hook from the main loop:
 *   - finishes watchdog re-enable after POE_WD_OFF_SECS
 *   - every POE_SAMPLE_SECS: samples all ports, updates energy counters,
 *     logs connect/disconnect events, updates STC8 PoE LEDs, runs link watchdog.
 */
void poe_tick(void) __banked
{
	if (machine.poe.chip != POE_HS104 || !hs_up || !hs_live)
		return;

	if (hs_wd_pending && ++hs_wd_wait >= POE_WD_OFF_SECS) {
		for (hs_n = 0; hs_n < machine.poe.n_ports; hs_n++) {
			if (((hs_wd_pending & hs_admin) >> hs_n) & 1) {
				hs_set = 1;
				port_admin_hw();
			}
		}
		hs_wd_pending = 0;
	}

	hs_secs++;
	if (poe_poll_enabled && !(hs_secs & 1))
		poe_heartbeat();
	if (hs_secs < POE_SAMPLE_SECS)
		return;
	hs_secs = 0;

	hs_mask = 0;
	for (poe_port_num = 0; poe_port_num < machine.poe.n_ports; poe_port_num++) {
		poe_get_port();
		hs_c = (uint8_t)(1 << poe_port_num);
		if (poe_st_on) {
			if (poe_port_num < 4) {
				hs_n = poe_port_num;
				port_map();
				hs_mask |= hs_bit;
			}
			/* mW = (0.5 V units * mA) / 2 */
			hs_energy[poe_port_num] += ((uint32_t)hs_v2 * poe_st_ma) >> 1;
			if (!(hs_prev_on & hs_c)) {
				hs_prev_on |= hs_c;
				print_string("PoE: port ");
				itoa(poe_port_num + 1);
				print_string(" powered, class ");
				if (poe_st_class == 0xff)
					write_char('-');
				else
					itoa(poe_st_class);
				write_char('\n');
			}
		} else if (hs_prev_on & hs_c) {
			hs_prev_on &= (uint8_t)~hs_c;
			print_string("PoE: port ");
			itoa(poe_port_num + 1);
			print_string(" power off\n");
		}

		/* Watchdog: powered without Ethernet link (POE_WD_LINK) or without RX
		 * packets (POE_WD_RX, which also covers link-down) for hs_wd_min minutes */
		hs_lport = phys_to_log_port(poe_port_num + 1);
		if (hs_wd_min[poe_port_num] && poe_st_on && hs_lport >= 0) {
			uint8_t wd_ok = 0;
			reg_read_m(RTL837X_REG_LINKS_STS);
			if ((sfr_data[(hs_lport >> 3) + 1] >> (hs_lport & 7)) & 1) {
				if (hs_wd_mode & hs_c) {
					STAT_GET(STAT_COUNTER_RX_PKTS, hs_lport);
					reg_read_m(RTL837X_STAT_V_LOW);
					hs_rx_cur = ((uint32_t)sfr_data[0] << 24)
						  | ((uint32_t)sfr_data[1] << 16)
						  | ((uint32_t)sfr_data[2] << 8)
						  | sfr_data[3];
					if (!(hs_wd_rx_init & hs_c) || hs_rx_cur != hs_wd_rx_prev[poe_port_num]) {
						hs_wd_rx_prev[poe_port_num] = hs_rx_cur;
						hs_wd_rx_init |= hs_c;
						wd_ok = 1;
					}
				} else {
					wd_ok = 1;
				}
			} else {
				hs_wd_rx_init &= (uint8_t)~hs_c;
			}
			if (wd_ok) {
				hs_wd_cnt[poe_port_num] = 0;
			} else if (++hs_wd_cnt[poe_port_num] >= (uint8_t)(hs_wd_min[poe_port_num] * 6)) {
				hs_wd_cnt[poe_port_num] = 0;
				hs_wd_rx_init &= (uint8_t)~hs_c;
				print_string("PoE: port ");
				itoa(poe_port_num + 1);
				print_string((hs_wd_mode & hs_c)
					     ? " watchdog: no rx, power-cycling\n"
					     : " watchdog: no link, power-cycling\n");
				hs_n = poe_port_num;
				hs_set = 0;
				port_admin_hw();
				hs_wd_pending |= hs_c;
				hs_wd_wait = 0;
				if (poe_port_num < 4)
					hs_mask &= (uint8_t)~hs_bit;
			}
		} else {
			hs_wd_cnt[poe_port_num] = 0;
			hs_wd_rx_init &= (uint8_t)~hs_c;
		}
	}

	hs104_leds_sync(hs_mask);
}

void poe_wd_set(uint8_t port_num, uint8_t minutes, uint8_t mode) __banked
{
	if (port_num >= machine.poe.n_ports)
		return;
	if (minutes > POE_WD_MAX_MIN)
		minutes = POE_WD_MAX_MIN;
	hs_wd_min[port_num] = minutes;
	hs_wd_cnt[port_num] = 0;
	hs_wd_rx_init &= (uint8_t)~(1 << port_num);
	if (mode == POE_WD_RX && minutes)
		hs_wd_mode |= (uint8_t)(1 << port_num);
	else
		hs_wd_mode &= (uint8_t)~(1 << port_num);
}

/* Decimal output of hs_calc into the HTTP buffer. */
static void out_dec(void)
{
	hs_k = 0;
	do {
		hs_dig[hs_k++] = (uint8_t)('0' + (uint8_t)(hs_calc % 10));
		hs_calc /= 10;
	} while (hs_calc);
	while (hs_k)
		char_to_html(hs_dig[--hs_k]);
}

/*
 * GET /poe.json:
 * {"up":true,"hw":true,"budget":65,"ports":[{"port":1,"admin":true,"on":true,
 *   "proto":0,"class":8,"v2":106,"ma":850,"e":12345,"wd":0}, ...]}
 */
void send_poe(void) __banked
{
	slen = strtox(outbuf, "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Type: application/json\r\n\r\n");
	str_code_to_html("{\"up\":");
	str_code_to_html(hs_up ? "true" : "false");
	str_code_to_html(",\"hw\":true,\"budget\":");
	hs_calc = hs_budget ? hs_budget : machine.poe.budget_w;	out_dec();
	str_code_to_html(",\"ports\":[");
	for (poe_port_num = 0; poe_port_num < machine.poe.n_ports; poe_port_num++) {
		if (hs_up) {
			poe_get_port();
		} else {
			poe_st_on = 0; poe_st_class = 0xff; hs_v2 = 0; poe_st_ma = 0;
			hs_st_proto = hs_proto[poe_port_num];
		}
		if (poe_port_num)
			char_to_html(',');
		str_code_to_html("{\"port\":");
		hs_calc = poe_port_num + 1;	out_dec();
		str_code_to_html(",\"admin\":");
		str_code_to_html(((hs_admin >> poe_port_num) & 1) ? "true" : "false");
		str_code_to_html(",\"on\":");
		str_code_to_html(poe_st_on ? "true" : "false");
		str_code_to_html(",\"proto\":");
		hs_calc = hs_st_proto;		out_dec();
		str_code_to_html(",\"class\":");
		hs_calc = poe_st_class;		out_dec();
		str_code_to_html(",\"v2\":");
		hs_calc = hs_v2;		out_dec();
		str_code_to_html(",\"ma\":");
		hs_calc = poe_st_ma;		out_dec();
		str_code_to_html(",\"e\":");
		hs_calc = hs_energy[poe_port_num]; out_dec();
		str_code_to_html(",\"wd\":");
		hs_calc = hs_wd_min[poe_port_num]; out_dec();
		str_code_to_html(",\"wdm\":");
		char_to_html(((hs_wd_mode >> poe_port_num) & 1) ? '1' : '0');
		char_to_html('}');
	}
	str_code_to_html("]}");
}

#endif /* POE_CHIP_HS104 */
