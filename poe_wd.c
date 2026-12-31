/*
 * Shared per-port PoE watchdog (link-down and RX-traffic inactivity modes).
 * This code is in the Public Domain.
 *
 * Lives in BANK4 and keeps all state in __xdata so direct RAM / overlay
 * usage does not increase. Chip drivers (poe_rtl8238.c, poe_hs104.c) call
 * poe_wd_rearm_tick() once per second and poe_wd_sample() every 10 s sample.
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

#ifdef POE_PRESENT

extern __xdata uint8_t sfr_data[4];
extern __code const struct machine machine;

#define POE_WD_MAX_MIN	40	// 40 min * 6 samples/min fits uint8_t
#define POE_WD_OFF_SECS	3

__xdata uint8_t poe_wd_min[8];		// watchdog timeout per port, minutes (0 = off)
__xdata uint8_t poe_wd_mode;		// bitmask: 0 = link, 1 = rx (no RX packets)

static __xdata uint8_t  wd_rx_init;	// bitmask: 1 once wd_rx_prev[n] is valid
static __xdata uint32_t wd_rx_prev[8];	// last sampled RX packet count (low 32 bits)
static __xdata uint32_t wd_rx_cur;
static __xdata uint8_t  wd_cnt[8];	// 10 s samples without link / RX frames
static __xdata uint8_t  wd_pending;	// ports turned off by watchdog awaiting re-enable
static __xdata uint8_t  wd_wait;	// seconds since watchdog disabled them
static __xdata int8_t   wd_lport;
static __xdata uint8_t  wd_c;
static __xdata uint8_t  wd_ok;

/*
 * Configure watchdog for one port (0-based): minutes without Ethernet link
 * (POE_WD_LINK) or without RX frames (POE_WD_RX, includes link-down) while
 * powered before the port is power-cycled. minutes = 0 disables it.
 */
void poe_wd_set(uint8_t port_num, __xdata uint8_t minutes, __xdata uint8_t mode) __banked
{
	if (port_num >= machine.poe.n_ports)
		return;
	if (minutes > POE_WD_MAX_MIN)
		minutes = POE_WD_MAX_MIN;
	poe_wd_min[port_num] = minutes;
	wd_cnt[port_num] = 0;
	wd_rx_init &= (uint8_t)~(1 << port_num);
	if (mode == POE_WD_RX && minutes)
		poe_wd_mode |= (uint8_t)(1 << port_num);
	else
		poe_wd_mode &= (uint8_t)~(1 << port_num);
}

void poe_wd_reset_pending(void) __banked
{
	wd_pending = 0;
	wd_wait = 0;
}

/*
 * Once-a-second re-arm timer: returns the bitmask of ports whose power-cut
 * hold time (POE_WD_OFF_SECS) has elapsed and clears wd_pending.
 */
uint8_t poe_wd_rearm_tick(void) __banked
{
	if (wd_pending && ++wd_wait >= POE_WD_OFF_SECS) {
		wd_c = wd_pending;
		wd_pending = 0;
		return wd_c;
	}
	return 0;
}

/*
 * Called every 10 s sample for poe_port_num (0-based) using poe_st_on.
 * Returns 1 if the watchdog tripped and the caller should immediately cut
 * power on poe_port_num (recorded in wd_pending for automatic re-enable after
 * POE_WD_OFF_SECS).
 */
uint8_t poe_wd_sample(void) __banked
{
	wd_c = (uint8_t)(1 << poe_port_num);
	wd_lport = phys_to_log_port(poe_port_num + 1);
	if (poe_wd_min[poe_port_num] && poe_st_on && wd_lport >= 0) {
		wd_ok = 0;
		reg_read_m(RTL837X_REG_LINKS_STS);
		if ((sfr_data[(wd_lport >> 3) + 1] >> (wd_lport & 7)) & 1) {
			if (poe_wd_mode & wd_c) {
				STAT_GET(STAT_COUNTER_RX_PKTS, wd_lport);
				reg_read_m(RTL837X_STAT_V_LOW);
				wd_rx_cur = ((uint32_t)sfr_data[0] << 24)
					  | ((uint32_t)sfr_data[1] << 16)
					  | ((uint32_t)sfr_data[2] << 8)
					  | sfr_data[3];
				if (!(wd_rx_init & wd_c) || wd_rx_cur != wd_rx_prev[poe_port_num]) {
					wd_rx_prev[poe_port_num] = wd_rx_cur;
					wd_rx_init |= wd_c;
					wd_ok = 1;
				}
			} else {
				wd_ok = 1;
			}
		} else {
			wd_rx_init &= (uint8_t)~wd_c;
		}
		if (wd_ok) {
			wd_cnt[poe_port_num] = 0;
		} else if (++wd_cnt[poe_port_num] >= (uint8_t)(poe_wd_min[poe_port_num] * 6)) {
			wd_cnt[poe_port_num] = 0;
			wd_rx_init &= (uint8_t)~wd_c;
			print_string("PoE: port ");
			itoa(poe_port_num + 1);
			print_string((poe_wd_mode & wd_c)
				     ? " watchdog: no rx, power-cycling\n"
				     : " watchdog: no link, power-cycling\n");
			wd_pending |= wd_c;
			wd_wait = 0;
			return 1;
		}
	} else {
		wd_cnt[poe_port_num] = 0;
		wd_rx_init &= (uint8_t)~wd_c;
	}
	return 0;
}

#endif /* POE_PRESENT */
