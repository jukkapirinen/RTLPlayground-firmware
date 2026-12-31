/*
 * test_poe_hs104.c - Off-target unit tests for poe_hs104.c against a simulated
 * Hasivo HS104PTI (0x0d) + STC8 PoE LED MCU (0x4d) on RTL8372 HW I2C0.
 *
 * poe_hs104.c is compiled UNMODIFIED from the firmware tree. Every register
 * read/write passes through the real RTL837X_REG_I2C_CTRL/IN/OUT register
 * engine in hw_mock.c, exercising exact bitfields, endianness, 0x40 execute
 * bits, 802.3bt Class 5-8 telemetry, energy accumulation, link watchdog,
 * STC8 LED sync, and /poe.json output.
 */
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "rtl837x_common.h"
#include "rtl837x_regs.h"
#include "rtl837x_port.h"
#include "machine.h"
#include "poe.h"
#include <test/support.h>
#include <test/hw_mock.h>

/* ---- Firmware environment stubs required by poe_hs104.c / machine.c ---- */
const struct machine machine = {
	.machine_name = "POEPlus S604GTP-2SX-SL",
	.isRTL8373 = 0,
	.log_to_phys_port = { NOP, NOP, NOP, 6, 1, 2, 3, 4, 5 },
	.poe = {
		.chip = POE_HS104,
		.addr0 = 0x0d,
		.addr1 = 0,
		.n_ports = 4,
		.budget_w = 65,
		.ch_rev = 0x00,
		.i2c = 0x00,		/* I2CBUS(GPIO47_I2C_SDA0, GPIO46_I2C_SCL0) */
		.led_addr = 0x4d,
		.proto_init = 0x01,
		.proto_def = { POE_PROTO_PACK4(POE_PROTO_BT, POE_PROTO_AT, POE_PROTO_AT, POE_PROTO_AT), 0 },
	},
};

struct machine_runtime machine_detected = { .isRTL8373 = 0 };

uint8_t outbuf[TCP_OUTBUF_SIZE];
uint16_t slen;
static unsigned delay_calls;
static uint16_t last_delay_ms;

void delay(uint16_t t) { delay_calls++; last_delay_ms = t; }
void print_byte(uint8_t v)
{
	static const char hex[] = "0123456789abcdef";
	write_char(hex[v >> 4]);
	write_char(hex[v & 0xf]);
}
void itoa_short(uint16_t v)
{
	char b[6]; int n = 0;
	do { b[n++] = (char)('0' + (v % 10)); v /= 10; } while (v);
	while (n--) write_char(b[n]);
}
uint16_t strtox(uint8_t *dst, const char *src)
{
	uint16_t n = 0;
	while (*src) { dst[n++] = (uint8_t)*src++; }
	dst[n] = 0;
	return n;
}
void char_to_html(char c)
{
	if (slen + 1 < TCP_OUTBUF_SIZE) {
		outbuf[slen++] = (uint8_t)c;
		outbuf[slen] = 0;
	}
}
void str_code_to_html(const char *s)
{
	while (*s) char_to_html(*s++);
}

/* ---- Simulated HS104PTI (0x0d) + STC8 LED MCU (0x4d) over HW I2C ---- */
static uint8_t  hs_regs[256];
static uint8_t  stc8_regs[256];
static bool     hs_present;
static bool     stc8_present;
static unsigned hs_pw_en_writes;
static unsigned hs_proto_writes;
static unsigned hs_bad_exec_writes;
static unsigned stc8_writes;
static unsigned stc8_bad_exec_writes;
static uint8_t  last_i2c_bus;

static void sim_reset(void)
{
	hw_reset();
	out_reset();
	memset(hs_regs, 0, sizeof(hs_regs));
	memset(stc8_regs, 0, sizeof(stc8_regs));
	hs_present = true;
	stc8_present = true;
	hs_pw_en_writes = 0;
	hs_proto_writes = 0;
	hs_bad_exec_writes = 0;
	stc8_writes = 0;
	stc8_bad_exec_writes = 0;
	last_i2c_bus = 0xff;
	delay_calls = 0;
	last_delay_ms = 0;

	/* Default standalone HS104PTI state after power-on:
	 * DEVID = 0x91, all 4 ports enabled (0x0f), Port 1 = BT/HiPoE, Ports 2-4 = AT */
	hs_regs[0x0c] = 0x91;
	hs_regs[0x14] = 0x0f;
	hs_regs[0x19] = 0x2a;	/* Port 1: 00 (BT 60W), Ports 2-4: 10 (AT 30W) */
	hs_regs[0x02] = (5300 >> 8) & 0xff;	/* 53.00 V */
	hs_regs[0x03] = 5300 & 0xff;
	/* Pre-seed SFP PIN_MUX_1 bits (SCL3/SDA3 = bits 5-6 = 10, SDA4 = bit 29 = 0)
	 * so we can prove HS104 pinmux never clobbers SFP pins. */
	hw_reg_set(RTL837X_PIN_MUX_1, 0x00000040u);
}

static void sim_set_be16(uint8_t reg, uint16_t val)
{
	hs_regs[reg]     = (uint8_t)((val >> 8) & 0xff);
	hs_regs[reg + 1] = (uint8_t)(val & 0xff);
}

static uint8_t sim_i2c_hook(uint32_t ctrl)
{
	uint8_t dev  = (uint8_t)((ctrl >> 3) & 0x7f);
	uint8_t bus  = (uint8_t)((ctrl >> 8) & 0x7c); /* SCL bits 6:5, SDA bits 4:2 */
	bool    wr   = (ctrl & I2C_CTRL_WRITE) != 0;
	uint8_t reg  = (uint8_t)(hw_reg_get(RTL837X_REG_I2C_IN) & 0xff);
	uint8_t data = (uint8_t)(hw_reg_get(RTL837X_REG_I2C_OUT) & 0xff);

	last_i2c_bus = bus;

	if (dev == 0x0d) {
		if (!hs_present)
			return 0;
		if (wr) {
			if (reg == 0x14) {
				hs_pw_en_writes++;
				if (!(data & 0x40)) {
					hs_bad_exec_writes++;
					return 1; /* Hardware ignores writes without 0x40 */
				}
				hs_regs[0x14] = data & 0x0f;
				/* Hardware cuts PW_STATUS immediately for disabled ports */
				hs_regs[0x01] &= (data & 0x0f);
			} else if (reg == 0x19) {
				hs_proto_writes++;
				hs_regs[0x19] = data;
			} else {
				hs_regs[reg] = data;
			}
			return 1;
		} else {
			hw_reg_set(RTL837X_REG_I2C_OUT, hs_regs[reg]);
			return 1;
		}
	}

	if (dev == 0x4d) {
		if (!stc8_present)
			return 0;
		if (wr) {
			stc8_writes++;
			if (reg == 0x01 && !(data & 0x40)) {
				stc8_bad_exec_writes++;
				return 1;
			}
			stc8_regs[reg] = data & 0x0f;
			return 1;
		} else {
			hw_reg_set(RTL837X_REG_I2C_OUT, stc8_regs[reg]);
			return 1;
		}
	}

	return 0; /* Unknown address NACKs */
}

static void tick_seconds(int secs)
{
	for (int i = 0; i < secs; i++)
		poe_tick();
}

int main(void)
{
	hw_i2c_hook = sim_i2c_hook;

	/* ---- Test 1: Pinmux & cold-boot probe (non-disruptive) ---- */
	printf("[test 1] pinmux & early boot probe (poe_hold)\n");
	sim_reset();
	poe_hold();
	uint32_t pm1 = hw_reg_get(RTL837X_PIN_MUX_1);
	CHECK((pm1 & 0x00000780u) == 0x00000280u, "PIN_MUX_1 sets SCL0 (bits 8:7=01) and SDA0 (bits 10:9=01)");
	CHECK((pm1 & 0x00000060u) == 0x00000040u, "PIN_MUX_1 preserves SFP SCL3/SDA3 bits (6:5=10)");
	CHECK(last_i2c_bus == 0x00, "I2C transfer targeted bus 0 (GPIO46/47)");
	CHECK(strstr(out_buf, "HS104 detected (DEVID 0x91)") != NULL, "poe_hold detected HS104 DEVID 0x91");
	CHECK(hs_pw_en_writes == 0 && hs_proto_writes == 0, "poe_hold does NOT disturb PW_EN or 802.3bt PROTOCOL");

	/* ---- Test 2: Deferred probe & wrong DEVID handling ---- */
	printf("[test 2] deferred probe & bad DEVID handling\n");
	sim_reset();
	hs_present = false;
	poe_hold();
	CHECK(strstr(out_buf, "probe deferred") != NULL, "poe_hold defers cleanly on NACK");
	hs_present = true;
	hs_regs[0x0c] = 0x42; /* Wrong chip ID */
	poe_bringup();
	CHECK(strstr(out_buf, "HS104 not found (DEVID 0x42)") != NULL, "poe_bringup rejects wrong DEVID");
	send_poe();
	CHECK(strstr((char *)outbuf, "\"up\":false") != NULL, "/poe.json reports up:false when probe failed");
	hs_regs[0x0c] = 0x91;
	poe_bringup();
	CHECK(strstr(out_buf, "HS104 detected (DEVID 0x91)") != NULL, "poe_bringup succeeds once DEVID 0x91 answers");

	/* ---- Test 3: Warm boot (no config changes) does NOT glitch PW_EN ---- */
	printf("[test 3] non-disruptive warm boot (poe_apply skips identical PW_EN)\n");
	sim_reset();
	hs_regs[0x01] = 0x08; /* Port 1 already powering a PD across reboot */
	poe_hold();
	poe_apply();
	CHECK(hs_pw_en_writes == 0, "poe_apply performs zero PW_EN writes when all ports already enabled");
	CHECK(hs_regs[0x14] == 0x0f && hs_regs[0x01] == 0x08, "attached PD stayed powered continuously");
	CHECK(stc8_writes == 1 && stc8_regs[0x01] == 0x08 && stc8_bad_exec_writes == 0,
	      "poe_apply synced STC8 PoE LED for port 1 (0x40 | 0x08)");

	/* ---- Test 4: Startup config disables port 2 before poe_apply ---- */
	printf("[test 4] startup config replay (`poe port 2 off`) before poe_apply\n");
	sim_reset();
	poe_hold();
	poe_port_set(1, 0); /* during execute_config(): must NOT write HW yet */
	CHECK(hs_pw_en_writes == 0 && hs_regs[0x14] == 0x0f,
	      "poe_port_set before poe_apply defers HW write until startup config completes");
	poe_apply();
	CHECK(hs_pw_en_writes == 1 && hs_regs[0x14] == 0x0b,
	      "poe_apply enforces `poe port 2 off` -> PW_EN = 0x0b");
	CHECK(hs_bad_exec_writes == 0, "PW_EN write carried 0x40 EXECUTE bit");
	poe_port_set(1, 1); /* runtime re-enable */
	CHECK(hs_regs[0x14] == 0x0f, "runtime port 2 on restores PW_EN = 0x0f");

	/* ---- Test 5: Reversed bitmask (0x08 >> ch) for all 4 ports + bounds check ---- */
	printf("[test 5] per-port enable/disable bit ordering (0x08 >> ch)\n");
	sim_reset();
	poe_hold();
	poe_apply();
	poe_port_set(0, 0); CHECK(hs_regs[0x14] == 0x07, "port 1 off clears 0x08 -> 0x07");
	poe_port_set(1, 0); CHECK(hs_regs[0x14] == 0x03, "port 2 off clears 0x04 -> 0x03");
	poe_port_set(2, 0); CHECK(hs_regs[0x14] == 0x01, "port 3 off clears 0x02 -> 0x01");
	poe_port_set(3, 0); CHECK(hs_regs[0x14] == 0x00, "port 4 off clears 0x01 -> 0x00");
	poe_port_set(4, 1); CHECK(hs_regs[0x14] == 0x00, "out-of-range port 5 safely ignored");
	poe_port_set(0, 1); CHECK(hs_regs[0x14] == 0x08, "port 1 on sets 0x08");
	poe_port_set(3, 1); CHECK(hs_regs[0x14] == 0x09, "port 4 on sets 0x01 -> 0x09");
	CHECK(hs_bad_exec_writes == 0, "every PW_EN write carried 0x40 EXECUTE bit");

	/* ---- Test 6: Port reset (power-cycle) ---- */
	printf("[test 6] poe_port_reset (enabled vs disabled port)\n");
	delay_calls = 0;
	poe_port_reset(1); /* port 2 is currently disabled */
	CHECK(delay_calls == 0 && hs_regs[0x14] == 0x09, "reset refuses administratively disabled port");
	poe_port_reset(0); /* port 1 is enabled */
	CHECK(delay_calls == 1 && last_delay_ms == 400 && hs_regs[0x14] == 0x09,
	      "reset on enabled port 1 power-cycled with delay(400) and re-enabled");

	/* ---- Test 7: Global off / on ---- */
	printf("[test 7] poe_global_set off / on\n");
	poe_global_set(0);
	CHECK(hs_regs[0x14] == 0x00 && stc8_regs[0x01] == 0x00, "global off disables all ports and clears LEDs");
	poe_global_set(1);
	CHECK(hs_regs[0x14] == 0x0f, "global on enables all 4 ports");

	/* ---- Test 8: 802.3bt (Class 8, 76 W) + 802.3at (Class 4) + 802.3af (Class 0) telemetry ---- */
	printf("[test 8] 802.3bt / HiPoE / AT / AF telemetry decoding & 14-bit masking\n");
	sim_reset();
	poe_hold();
	poe_apply();
	hs_regs[0x01] = 0x0e; /* Ports 1, 2, 3 delivering; Port 4 idle */
	/* Set reserved upper 2 bits (0xC000) to confirm 14-bit (& 0x3fff) masking */
	sim_set_be16(0x02, 0xc000u | 5350u); /* 53.50 V -> v2 = 107, volt = 54 */
	sim_set_be16(0x04, 0x8000u | 1420u); /* Port 1: 1420 mA (76.0 W, 802.3bt!) */
	sim_set_be16(0x06, 310u);            /* Port 2: 310 mA (16.6 W, 802.3at) */
	sim_set_be16(0x08, 75u);             /* Port 3: 75 mA (4.0 W, 802.3af) */
	hs_regs[0x0d] = 8;                   /* Port 1: Class 8 (BT) */
	hs_regs[0x0e] = 4;                   /* Port 2: Class 4 (AT) */
	hs_regs[0x0f] = 0;                   /* Port 3: Class 0 (AF) */
	hs_regs[0x10] = 0x0f;                /* Port 4: idle (invalid class ignored) */

	poe_port_num = 0; poe_get_port();
	CHECK(poe_st_admin == 1 && poe_st_on == 1 && poe_st_class == 8 && poe_st_volt == 54 && poe_st_ma == 1420,
	      "Port 1: BT Class 8, 54 V (rounded from 53.5 V), 1420 mA (14-bit masked)");
	poe_port_num = 1; poe_get_port();
	CHECK(poe_st_admin == 1 && poe_st_on == 1 && poe_st_class == 4 && poe_st_ma == 310,
	      "Port 2: AT Class 4, 310 mA");
	poe_port_num = 2; poe_get_port();
	CHECK(poe_st_admin == 1 && poe_st_on == 1 && poe_st_class == 0 && poe_st_ma == 75,
	      "Port 3: AF Class 0, 75 mA");
	poe_port_num = 3; poe_get_port();
	CHECK(poe_st_admin == 1 && poe_st_on == 0 && poe_st_class == 0xff && poe_st_volt == 0 && poe_st_ma == 0,
	      "Port 4: idle reports on=0, class=0xff, 0 V, 0 mA");

	/* Invalid class > 8 while delivering -> clamped to 0xff */
	hs_regs[0x01] = 0x0f;
	hs_regs[0x10] = 12;
	poe_port_num = 3; poe_get_port();
	CHECK(poe_st_on == 1 && poe_st_class == 0xff, "invalid class > 8 clamps to 0xff");
	hs_regs[0x01] = 0x0e;

	/* ---- Test 9: Fallback to PORT_POWER (0x21..0x28) if PORT_I reads 0 ---- */
	printf("[test 9] PORT_POWER (0x21) fallback when PORT_I reads 0\n");
	sim_set_be16(0x02, 5000u);           /* 50.00 V -> v2 = 100 */
	sim_set_be16(0x06, 0u);              /* Port 2 PORT_I = 0 */
	sim_set_be16(0x23, 2400u);           /* Port 2 PORT_POWER = 2400 * 10 mW = 24.0 W */
	poe_port_num = 1; poe_get_port();
	CHECK(poe_st_ma == 480, "24.0 W / 50.0 V derives 480 mA from PORT_POWER fallback");
	/* Restore Test 8 values */
	sim_set_be16(0x02, 5350u);
	sim_set_be16(0x06, 310u);

	/* ---- Test 10: /poe.json contract ---- */
	printf("[test 10] /poe.json HTTP response & JSON schema\n");
	send_poe();
	CHECK(strstr((char *)outbuf, "HTTP/1.1 200 OK") == (char *)outbuf, "/poe.json starts with HTTP 200 OK");
	CHECK(strstr((char *)outbuf, "{\"up\":true,\"hw\":true,\"budget\":65,\"ports\":[") != NULL,
	      "/poe.json reports up:true, hw:true (standalone PSE) and 65 W budget");
	CHECK(strstr((char *)outbuf, "{\"port\":1,\"admin\":true,\"on\":true,\"proto\":0,\"class\":8,\"v2\":107,\"ma\":1420,") != NULL,
	      "/poe.json port 1 encodes BT proto:0, Class 8, v2=107 (53.5V), 1420mA");
	CHECK(strstr((char *)outbuf, "{\"port\":4,\"admin\":true,\"on\":false,\"proto\":2,\"class\":255,\"v2\":0,\"ma\":0,") != NULL,
	      "/poe.json port 4 encodes idle port with AT proto:2");

	/* ---- Test 11: Energy accumulation, PD events & STC8 LED sync in poe_tick ---- */
	printf("[test 11] poe_tick energy integration, connect/disconnect logs, STC8 LED sync\n");
	out_reset();
	stc8_writes = 0;
	/* First 10 s sample: ports 1, 2, 3 powered -> LED nibble = 0x0e */
	tick_seconds(10);
	CHECK(strstr(out_buf, "PoE: port 1 powered, class 8") != NULL, "logged port 1 powered (class 8)");
	CHECK(strstr(out_buf, "PoE: port 3 powered, class 0") != NULL, "logged port 3 powered (class 0)");
	CHECK(stc8_regs[0x01] == 0x0e && stc8_writes == 1 && stc8_bad_exec_writes == 0,
	      "STC8 LED updated once to 0x40 | 0x0e");
	/* Second 10 s sample with unchanged ports: energy doubles, STC8 is NOT rewritten */
	tick_seconds(10);
	CHECK(stc8_writes == 1, "STC8 LED not redundantly written when mask unchanged");
	send_poe();
	/* 2 samples of (107 * 1420) >> 1 = 2 * 75970 = 151940 */
	CHECK(strstr((char *)outbuf, "\"e\":151940,") != NULL, "energy counter accumulated 151940 (mW*10s) over 20s");
	/* Unplug port 2 & 3 -> only port 1 remains powered */
	out_reset();
	hs_regs[0x01] = 0x08;
	tick_seconds(10);
	CHECK(strstr(out_buf, "PoE: port 2 power off") != NULL && strstr(out_buf, "PoE: port 3 power off") != NULL,
	      "logged power-off events for ports 2 and 3");
	CHECK(stc8_regs[0x01] == 0x08 && stc8_writes == 2, "STC8 LED updated to 0x08 (port 1 only)");

	/* ---- Test 12: Missing STC8 LED MCU tolerance ---- */
	printf("[test 12] graceful operation if STC8 LED MCU (0x4d) NACKs\n");
	stc8_present = false;
	hs_regs[0x01] = 0x0c; /* Ports 1 & 2 */
	tick_seconds(10);
	poe_port_num = 1; poe_get_port();
	CHECK(poe_st_on == 1, "HS104 telemetry continues unaffected when STC8 NACKs");
	stc8_present = true;

	/* ---- Test 13: Link watchdog (RTL8372 physical->logical port 1->4 mapping) ---- */
	printf("[test 13] link watchdog on port 1 (RTL8372 logical port 4)\n");
	sim_reset();
	poe_hold();
	poe_apply();
	hs_regs[0x01] = 0x08; /* Port 1 powered */
	sim_set_be16(0x04, 200u);
	hs_regs[0x0d] = 4;
	poe_wd_set(0, 1, POE_WD_LINK); /* 1 minute = 6 samples of 10s */
	/* Link UP on logical port 4 -> sfr_data[1] bit 4 -> RTL837X_REG_LINKS_STS bit 20 (byte 1 = bits 23:16) */
	hw_reg_set(RTL837X_REG_LINKS_STS, 1u << (16 + 4));
	tick_seconds(80); /* 8 samples > 6, must NOT power-cycle while link is up */
	CHECK(hs_regs[0x14] == 0x0f, "watchdog does NOT power-cycle while logical port 4 link is up");
	/* Now drop link on logical port 4 */
	out_reset();
	hw_reg_set(RTL837X_REG_LINKS_STS, 0u);
	tick_seconds(60); /* 6 samples of 10s -> triggers watchdog cut! */
	CHECK(hs_regs[0x14] == 0x07, "watchdog cuts port 1 (0x08 -> 0x07) after 1 min without link");
	CHECK(strstr(out_buf, "port 1 watchdog: no link, power-cycling") != NULL, "watchdog logged power-cycle");
	CHECK(stc8_regs[0x01] == 0x00, "STC8 LED turned off during watchdog power cut");
	/* 3 seconds later, watchdog automatically restores port 1 */
	tick_seconds(3);
	CHECK(hs_regs[0x14] == 0x0f, "watchdog automatically re-enabled port 1 after 3 s");

	/* ---- Test 13b: RX-traffic watchdog (link UP, zero RX packets) ---- */
	printf("[test 13b] RX-traffic watchdog on port 1 (link UP, frozen RX counter)\n");
	tick_seconds(7); /* align hs_secs back to 0 after Test 13's 3 s restore */
	hs_regs[0x01] = 0x08; /* PD powered back up on port 1 */
	poe_wd_set(0, 1, POE_WD_RX); /* 1 minute = 6 samples of 10s in RX mode */
	hw_reg_set(RTL837X_REG_LINKS_STS, 1u << (16 + 4));
	/* Verify /poe.json reports wd:1 and wdm:1 */
	slen = 0; outbuf[0] = 0;
	send_poe();
	CHECK(strstr((char *)outbuf, "\"port\":1") != NULL && strstr((char *)outbuf, "\"wd\":1,\"wdm\":1") != NULL,
	      "/poe.json reports wd:1 and wdm:1 for RX mode");
	/* While RX packet counter increments every sample, port must NOT power-cycle */
	for (uint64_t pkt = 100; pkt < 108; pkt++) {
		hw_counter_set(4, STAT_COUNTER_RX_PKTS, pkt);
		tick_seconds(10);
	}
	CHECK(hs_regs[0x14] == 0x0f, "RX watchdog does NOT power-cycle while RX packets increase");
	/* Now freeze RX counter with link still UP: after 6 samples (1 min) it must power-cycle */
	out_reset();
	tick_seconds(60);
	CHECK(hs_regs[0x14] == 0x07, "RX watchdog cuts port 1 after 1 min of 0 RX packets (even with link UP)");
	CHECK(strstr(out_buf, "port 1 watchdog: no rx, power-cycling") != NULL, "RX watchdog logged no rx power-cycle");
	tick_seconds(3);
	CHECK(hs_regs[0x14] == 0x0f, "RX watchdog automatically re-enabled port 1 after 3 s");
	poe_wd_set(0, 0, POE_WD_LINK); /* disable watchdog */

	/* ---- Test 14: Console `poe status`, `poe info`, `poe load` & PROTOCOL preservation ---- */
	printf("[test 14] console commands (`poe status`, `poe info`, `poe load`) & PROTOCOL intact\n");
	out_reset();
	hs_regs[0x01] = 0x08;
	sim_set_be16(0x1d, 7600u); /* 76.00 W total */
	poe_status_print();
	CHECK(strstr(out_buf, "Port Admin Proto Power Class   V    mA") != NULL, "poe status prints header with Proto");
	CHECK(strstr(out_buf, " 1    on    BT    yes") != NULL && strstr(out_buf, " 4    on    AT    no ") != NULL,
	      "poe status prints BT on port 1 and AT on idle port 4");
	out_reset();
	poe_info_print();
	CHECK(strstr(out_buf, "PoE: HS104 ready, budget 65W") != NULL, "poe info prints chip & budget");
	CHECK(strstr(out_buf, "id=91") != NULL && strstr(out_buf, "proto=2a") != NULL,
	      "poe info dumps DEVID 0x91 and intact PROTOCOL 0x2a");
	out_reset();
	poe_load();
	CHECK(strstr(out_buf, "HS104 ready") != NULL, "poe load re-probes cleanly");
	CHECK(hs_proto_writes == 0 && hs_regs[0x19] == 0x2a,
	      "HS104 PROTOCOL register (0x19) skipped redundant write when already 0x2a");

	/* ---- Test 15: Cold-boot default PROTOCOL init & startup config override ---- */
	printf("[test 15] cold-boot PROTOCOL default init & startup config override\n");
	sim_reset();
	hs_regs[0x19] = 0xff; /* Simulate cold-boot default (all AF) */
	poe_hold();
	CHECK(hs_proto_writes == 0 && hs_regs[0x19] == 0xff,
	      "poe_hold defers PROTOCOL write until poe_apply");
	poe_apply();
	CHECK(hs_proto_writes == 1 && hs_regs[0x19] == 0x2a,
	      "poe_apply programs default PROTOCOL 0x2a (Port 1=BT, Ports 2-4=AT)");

	/* Startup config replay: `poe proto 1 hipoe` before poe_apply */
	sim_reset();
	poe_hold();
	poe_proto_set(0, POE_PROTO_HIPOE);
	CHECK(hs_proto_writes == 0 && hs_regs[0x19] == 0x2a,
	      "poe_proto_set before poe_apply defers HW write");
	poe_apply();
	CHECK(hs_proto_writes == 1 && hs_regs[0x19] == 0x6a,
	      "poe_apply enforces `poe proto 1 hipoe` -> PROTOCOL = 0x6a (01_10_10_10)");

	/* ---- Test 16: Runtime poe_proto_set bit mapping (3-ch)*2 (C0/30/0C/03) ---- */
	printf("[test 16] runtime poe_proto_set (BT/HiPoE/AT/AF) bit positions & /poe.json\n");
	sim_reset();
	poe_hold();
	poe_apply();
	CHECK(hs_proto_writes == 0 && hs_regs[0x19] == 0x2a, "warm boot starts at 0x2a with 0 writes");
	out_reset();
	poe_proto_set(0, POE_PROTO_HIPOE);
	CHECK(hs_regs[0x19] == 0x6a && strstr(out_buf, "PoE: port 1 protocol HiPoE") != NULL,
	      "port 1 HiPoE sets bits 7:6 = 01 -> 0x6a");
	out_reset();
	poe_proto_set(1, POE_PROTO_AF);
	CHECK(hs_regs[0x19] == 0x7a && strstr(out_buf, "PoE: port 2 protocol AF") != NULL,
	      "port 2 AF sets bits 5:4 = 11 -> 0x7a");
	out_reset();
	poe_proto_set(2, POE_PROTO_BT);
	CHECK(hs_regs[0x19] == 0x72 && strstr(out_buf, "PoE: port 3 protocol BT") != NULL,
	      "port 3 BT sets bits 3:2 = 00 -> 0x72");
	out_reset();
	poe_proto_set(3, POE_PROTO_HIPOE);
	CHECK(hs_regs[0x19] == 0x71 && strstr(out_buf, "PoE: port 4 protocol HiPoE") != NULL,
	      "port 4 HiPoE sets bits 1:0 = 01 -> 0x71");
	/* Bounds checks */
	poe_proto_set(4, POE_PROTO_BT);
	poe_proto_set(0, 4);
	poe_proto_set(0, 0xff);
	CHECK(hs_regs[0x19] == 0x71, "out-of-range port or protocol safely ignored");
	send_poe();
	CHECK(strstr((char *)outbuf, "\"port\":1,\"admin\":true,\"on\":false,\"proto\":1,") != NULL &&
	      strstr((char *)outbuf, "\"port\":2,\"admin\":true,\"on\":false,\"proto\":3,") != NULL &&
	      strstr((char *)outbuf, "\"port\":3,\"admin\":true,\"on\":false,\"proto\":0,") != NULL &&
	      strstr((char *)outbuf, "\"port\":4,\"admin\":true,\"on\":false,\"proto\":1,") != NULL,
	      "/poe.json reflects updated proto 1/3/0/1 on all 4 idle ports");

	/* ---- Test 17: Runtime poe_budget_set (1..999 W), bounds & startup replay ---- */
	printf("[test 17] runtime poe_budget_set (1..999 W), bounds & startup replay\n");
	sim_reset();
	poe_hold();
	poe_budget_set(120); /* during startup config before poe_apply */
	poe_apply();
	send_poe();
	CHECK(strstr((char *)outbuf, "\"budget\":120,") != NULL,
	      "startup `poe budget 120` survives poe_apply and shows in /poe.json");
	out_reset();
	poe_budget_set(300); /* > 255 W verifies uint16_t path */
	CHECK(strstr(out_buf, "PoE: budget set to 300W") != NULL, "poe_budget_set(300) logs 300W");
	out_reset();
	poe_info_print();
	CHECK(strstr(out_buf, "budget 300W") != NULL, "poe info prints 300W via itoa_short");
	poe_budget_set(0);
	poe_budget_set(1000);
	send_poe();
	CHECK(strstr((char *)outbuf, "\"budget\":300,") != NULL,
	      "out-of-range budgets (0, 1000) safely rejected");

	printf("\nHS104 PoE tests: %d checks, %d failed\n", tests_run, tests_failed);
	return tests_failed ? 1 : 0;
}
