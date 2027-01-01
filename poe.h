#ifndef _POE_H_
#define _POE_H_

/*
 * Generic, chip-agnostic PoE interface (based on PR #265 by Tobiasz).
 *
 * A per-chip driver implements these operations (poe_rtl8238.c, selected by a
 * board's POE_CHIP_* macro in its PCB source). The console (`poe ...`)
 * and the boot bring-up call only this interface. Multi-field status is
 * returned in xdata globals (never function locals) to keep the 8051 overlay
 * segment small.
 */

#include <stdint.h>

/* Early boot hook (right after flash_init): keeps a PSE whose firmware is
 * already running (warm reboot, no power cycle), otherwise uploads it. */
void poe_hold(void) __banked;

/* Late boot hook (after PHY init): uploads only if the early hook could not. */
void poe_bringup(void) __banked;

/* `poe load`: force a PSE reset and fresh upload (power-cycles all PDs). */
void poe_load(void) __banked;

#ifdef POE_CHIP_RTL8238
/* `poe stash [rtl8238b|rtl8238c|clear]`: copy a validated PSE firmware image
 * into the preserved upper-flash slot (0x1f0000 on >= 2 MB flash) so future
 * blob-free firmware images keep PoE working across OTA updates. */
enum {
	POE_STASH_AUTO   = 0,
	POE_STASH_8238B  = 1,
	POE_STASH_8238C  = 2,
	POE_STASH_CLEAR  = 3,
};
#define POE_PSE_UPPER_ADDR	0x1f0000UL
#define POE_PSE_MAX		0x8000UL
#define PSE_CHIP_ID_8238B	0x000f
#define PSE_CHIP_ID_8238C	0x000b
extern __xdata uint16_t poe_active_chip_id;
void poe_stash(uint8_t mode) __banked;
uint8_t poe_pse_can_upload(void) __banked;
uint8_t poe_pse_verify_upper(void) __banked;
#endif

/* Enable/disable PoE on a single port. port_num is 0-based. */
void poe_port_set(uint8_t port_num, uint8_t port_on) __banked;

/* Enable/disable all ports at once. */
void poe_global_set(uint8_t on) __banked;

/* Print a per-port status table on the console (`poe status`). */
void poe_status_print(void) __banked;

/* Raw controller state dump (`poe info`), for diagnostics. */
void poe_info_print(void) __banked;

/* Apply the per-port admin state; called once after the startup config ran.
 * Until then `poe port` only records the state and ports stay off. */
void poe_apply(void) __banked;

/* Power-cycle one port (0-based): off, ~2 s, on. */
void poe_port_reset(uint8_t port_num) __banked;

/* Watchdog modes for poe_wd_set(). */
enum {
	POE_WD_LINK = 0,	// power-cycle when powered and Ethernet link is down
	POE_WD_RX   = 1,	// power-cycle when powered and no RX packets arrive (includes link down)
};

/* Shared watchdog configuration/state implemented in poe_wd.c (BANK4, __xdata). */
extern __xdata uint8_t poe_wd_min[8];	// timeout per port in minutes (0 = off)
extern __xdata uint8_t poe_wd_mode;	// bitmask: 0 = link, 1 = rx

/* Watchdog for one port (0-based): power-cycle it when it delivers power
 * but has had no link (POE_WD_LINK) or no RX frames (POE_WD_RX) for `minutes`
 * (1..40), 0 = off. */
void poe_wd_set(uint8_t port_num, __xdata uint8_t minutes, __xdata uint8_t mode) __banked;

/* Driver hooks into shared poe_wd.c state machine.
 * poe_wd_sample() reads the existing xdata globals poe_port_num & poe_st_on
 * so zero direct-RAM parameter slots are allocated. */
void poe_wd_reset_pending(void) __banked;
uint8_t poe_wd_rearm_tick(void) __banked;
uint8_t poe_wd_sample(void) __banked;

/* Runtime PoE power budget override in watts (1..999). */
void poe_budget_set(uint16_t watts) __banked;

#ifdef POE_CHIP_HS104
/* Set per-port PSE protocol mode (0-based port; POE_PROTO_BT/HIPOE/AT/AF). */
void poe_proto_set(uint8_t port_num, uint8_t proto) __banked;
#endif

/* Once-a-second hook from the main loop: energy counters, PD events, host poll. */
void poe_tick(void) __banked;

/* GET /poe.json */
void send_poe(void) __banked;

/* Periodic host poll, called every ~2 s from the main loop once PoE is up.
 * The PSE application appears to reset itself if the host stays silent after
 * the upload (the OEM firmware polls it continuously); this keeps it alive. */
void poe_heartbeat(void) __banked;
extern __xdata uint8_t poe_poll_enabled;	// `poe poll on|off`, default off

/*
 * Normalized per-port status: set poe_port_num (0-based), call poe_get_port(),
 * read back the fields below.
 */
extern __xdata uint8_t  poe_port_num;	// input: port 0-based
extern __xdata uint8_t  poe_st_admin;	// 1 = administratively enabled
extern __xdata uint8_t  poe_st_on;	// 1 = delivering power to a PD
extern __xdata uint8_t  poe_st_class;	// PD class 0..8 (0xff = none / unknown)
extern __xdata uint8_t  poe_st_volt;	// port voltage, volts
extern __xdata uint16_t poe_st_ma;	// port current, mA
void poe_get_port(void) __banked;

#endif
