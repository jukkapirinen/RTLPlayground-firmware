/*
 * test_poe_rtl8238_upper.c - Host unit tests for poe_rtl8238.c upper-flash
 * PSE image fallback (0x1f0000 on >= 2 MB flash) and `poe stash` command.
 *
 * Compiles poe_rtl8238.c UNMODIFIED against a simulated 2 MB (or 1 MB) SPI
 * flash and a mock bit-banged I2C RTL8238B slave on GPIO46/47.
 */
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "rtl837x_common.h"
#include "rtl837x_regs.h"
#include "rtl837x_flash.h"
#include "machine.h"
#include "poe.h"
#include <test/support.h>
#include <test/hw_mock.h>

/* ---- Firmware environment stubs ---- */
const struct machine machine = {
	.machine_name = "keepLiNK KP-9000-9XHPML-X",
	.isRTL8373 = 1,
	.log_to_phys_port = { 1, 2, 3, 4, 5, 6, 7, 8, 9 },
	.poe = {
		.chip = POE_RTL8238,
		.addr0 = 0x20,
		.addr1 = 0x21,
		.n_ports = 8,
		.budget_w = 120,
		.ch_rev = 0x01,
	},
};

struct machine_runtime machine_detected = { .isRTL8373 = 1 };

uint8_t EA;
uint8_t outbuf[TCP_OUTBUF_SIZE];
uint16_t slen;
struct flash_region_t flash_region;
uint32_t flash_size;

static uint8_t  sim_flash[0x200000];
static uint32_t sim_flash_cap = 0x200000UL;
static unsigned flash_erase_count;
static unsigned flash_write_count;
static unsigned flash_jedec_calls;
static uint8_t  flash_dio_state = 1;
static unsigned flash_sio_violation;

void delay(uint16_t t) { (void)t; }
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

/* ---- Simulated SPI NOR Flash ---- */
void flash_init(uint8_t enable_dio)
{
	flash_dio_state = enable_dio;
}

void flash_read_jedecid(void)
{
	flash_jedec_calls++;
	flash_size = sim_flash_cap;
}

void flash_read_bulk(uint8_t *dst)
{
	for (uint16_t i = 0; i < flash_region.len; i++) {
		uint32_t a = (flash_region.addr + i) % sim_flash_cap;
		dst[i] = sim_flash[a];
	}
}

void flash_sector_erase(void)
{
	if (flash_dio_state)
		flash_sio_violation++;
	uint32_t base = flash_region.addr & ~(uint32_t)(FLASH_SECTOR_SIZE - 1);
	if (base + FLASH_SECTOR_SIZE <= sim_flash_cap) {
		memset(&sim_flash[base], 0xff, FLASH_SECTOR_SIZE);
		flash_erase_count++;
	}
}

void flash_write_bytes(uint8_t *ptr)
{
	if (flash_dio_state)
		flash_sio_violation++;
	for (uint16_t i = 0; i < flash_region.len; i++) {
		uint32_t a = flash_region.addr + i;
		if (a < sim_flash_cap) {
			/* Real NOR flash can only clear 1 -> 0 bits */
			sim_flash[a] &= ptr[i];
		}
	}
	flash_write_count++;
}

/* ---- Synthetic Realtek PSE container generator (matches extract_pse_image.py) ---- */
static uint16_t build_pse_image(uint8_t *dst, uint16_t chip_id, uint16_t payload_bytes, uint8_t seed)
{
	uint16_t total = (uint16_t)(16 + payload_bytes + 4);
	memset(dst, 0, total);
	dst[0] = 0x00; dst[1] = 0x00;
	dst[2] = 0x39; dst[3] = 0x82;
	dst[4] = (uint8_t)(chip_id & 0xff);
	dst[5] = (uint8_t)(chip_id >> 8);
	/* Put payload length in section 0 */
	dst[6] = (uint8_t)(payload_bytes & 0xff);
	dst[7] = (uint8_t)(payload_bytes >> 8);
	for (uint16_t i = 0; i < payload_bytes; i++)
		dst[16 + i] = (uint8_t)((seed + i * 37u) & 0xff);

	uint32_t sum = 0;
	for (uint16_t off = 0; off < total - 4; off += 4) {
		uint32_t w = (uint32_t)dst[off]
			   | ((uint32_t)dst[off + 1] << 8)
			   | ((uint32_t)dst[off + 2] << 16)
			   | ((uint32_t)dst[off + 3] << 24);
		sum += w;
	}
	uint32_t trailer = (uint32_t)(0UL - sum);
	dst[total - 4] = (uint8_t)(trailer & 0xff);
	dst[total - 3] = (uint8_t)((trailer >> 8) & 0xff);
	dst[total - 2] = (uint8_t)((trailer >> 16) & 0xff);
	dst[total - 1] = (uint8_t)((trailer >> 24) & 0xff);
	return total;
}

static const uint8_t factory_mac[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };

static void reset_sim(uint32_t cap)
{
	hw_reset();
	out_reset();
	memset(sim_flash, 0xff, sizeof(sim_flash));
	/* Seed factory MAC sector at 0x1fc000 (on 2 MB flash) to verify untouched */
	memcpy(&sim_flash[0x1fc000], factory_mac, 6);
	sim_flash[0x1f8000] = 0xa5; /* guard byte immediately after 0x1f0000..0x1f7fff */
	sim_flash[0x1f9000] = 0x5a; /* OEM logo sector sentinel */
	sim_flash_cap = cap;
	flash_size = 0; /* simulate pre-check_and_flash_update_image state */
	flash_erase_count = 0;
	flash_write_count = 0;
	flash_jedec_calls = 0;
	flash_dio_state = 1;
	flash_sio_violation = 0;
	/* Bit-banged I2C SDA input reads low (ACK) by default; GPIO_32_63_INPUT=0 */
	hw_reg_set(RTL837X_REG_GPIO_32_63_INPUT, 0u);
}

int main(void)
{
	static uint8_t img_b[2048];
	static uint8_t img_c[1024];
	uint16_t len_b = build_pse_image(img_b, 0x000f, 1024, 0x11); /* 1044 B RTL8238B */
	uint16_t len_c = build_pse_image(img_c, 0x000b, 512,  0x77); /* 532 B RTL8238C */

	/* ---- Test 1: Embedded image at 0x60000 takes precedence ---- */
	printf("[test 1] embedded 0x060000 image validated & used first\n");
	reset_sim(0x200000UL);
	memcpy(&sim_flash[0x060000], img_b, len_b);
	memcpy(&sim_flash[0x1f0000], img_c, len_c);
	poe_load();
	CHECK(strstr(out_buf, "1044 bytes (RTL8238B) at 0x060000, OK, uploading") != NULL,
	      "poe_load prefers embedded 0x060000 over 0x1f0000");

	/* ---- Test 2: Blob-free firmware (0x60000 blank) boots from 0x1f0000 ---- */
	printf("[test 2] blob-free firmware falls back to 0x1f0000 (even when flash_size==0)\n");
	reset_sim(0x200000UL);
	memcpy(&sim_flash[0x1f0000], img_b, len_b);
	poe_load();
	CHECK(flash_jedec_calls == 1 && flash_size == 0x200000UL,
	      "auto-probed flash_size via flash_read_jedecid()");
	CHECK(strstr(out_buf, "1044 bytes (RTL8238B) at 0x1f0000, OK, uploading") != NULL,
	      "poe_load uploaded valid RTL8238B image from 0x1f0000");

	/* ---- Test 3: Corrupt checksum at 0x1f0000 is rejected ---- */
	printf("[test 3] 1-bit checksum corruption at 0x1f0000 rejected\n");
	reset_sim(0x200000UL);
	memcpy(&sim_flash[0x1f0000], img_b, len_b);
	sim_flash[0x1f0000 + 200] ^= 0x01; /* flip 1 bit */
	poe_load();
	CHECK(strstr(out_buf, "NOT FOUND or invalid (checked 0x060000, 0x1f0000)") != NULL,
	      "corrupt 32-bit zero-sum image at 0x1f0000 cleanly rejected");

	/* ---- Test 4: 1 MB flash refuses upper-flash fallback & poe stash ---- */
	printf("[test 4] 1 MB flash safely skips 0x1f0000 and refuses poe stash\n");
	reset_sim(0x100000UL);
	poe_load();
	CHECK(strstr(out_buf, "checked 0x060000) - PoE stays off") != NULL,
	      "1 MB flash does not attempt 0x1f0000 read");
	out_reset();
	poe_stash(POE_STASH_AUTO);
	CHECK(strstr(out_buf, "stash requires >= 2 MB flash") != NULL && flash_erase_count == 0,
	      "poe stash refuses < 2 MB flash without touching flash");

	/* ---- Test 5: `poe stash` copies 0x60000 -> 0x1f0000, verifies, and skips re-write ---- */
	printf("[test 5] poe stash copies 0x060000 -> 0x1f0000 and preserves OEM/MAC sectors\n");
	reset_sim(0x200000UL);
	memcpy(&sim_flash[0x060000], img_b, len_b);
	poe_stash(POE_STASH_AUTO);
	CHECK(strstr(out_buf, "stashed 1044 B (RTL8238B) from 0x060000 to 0x1f0000, verified OK") != NULL,
	      "poe stash copied and verified 0x060000 -> 0x1f0000");
	CHECK(memcmp(&sim_flash[0x1f0000], img_b, len_b) == 0, "0x1f0000 matches source byte-for-byte");
	CHECK(flash_sio_violation == 0 && flash_dio_state == 1,
	      "flash switched to SIO for write and restored DIO afterward");
	CHECK(flash_erase_count == 1, "only erased the 1 sector needed for 1044 B image");
	CHECK(memcmp(&sim_flash[0x1fc000], factory_mac, 6) == 0 &&
	      sim_flash[0x1f8000] == 0xa5 && sim_flash[0x1f9000] == 0x5a,
	      "guard sector 0x1f8000, OEM 0x1f9000, and factory MAC 0x1fc000 untouched");

	/* Second `poe stash` must detect identical copy and do zero erases/writes */
	out_reset();
	flash_erase_count = 0;
	flash_write_count = 0;
	poe_stash(POE_STASH_AUTO);
	CHECK(strstr(out_buf, "0x1f0000 already up to date") != NULL &&
	      flash_erase_count == 0 && flash_write_count == 0,
	      "repeat poe stash skips flash wear when already identical");

	/* Erase 0x60000 (simulating subsequent blob-free OTA update) -> poe_load still works! */
	memset(&sim_flash[0x060000], 0xff, 0x8000);
	out_reset();
	poe_load();
	CHECK(strstr(out_buf, "1044 bytes (RTL8238B) at 0x1f0000, OK, uploading") != NULL,
	      "blob-free firmware boots from stashed 0x1f0000 after 0x060000 wiped");

	/* ---- Test 6: `poe stash` scans unaligned stock flash (0x0f8333) ---- */
	printf("[test 6] poe stash scans unaligned stock flash offset 0x0f8333\n");
	reset_sim(0x200000UL);
	/* Put a false signature (bad checksum) at 0x09003d (straddling 61-byte boundary!) */
	sim_flash[0x09003d] = 0x00; sim_flash[0x09003e] = 0x00;
	sim_flash[0x09003f] = 0x39; sim_flash[0x090040] = 0x82;
	/* Put real RTL8238B image at unaligned 0x0f8333 (actual KeepLink/MokerLink offset!) */
	memcpy(&sim_flash[0x0f8333], img_b, len_b);
	poe_stash(POE_STASH_AUTO);
	CHECK(strstr(out_buf, "found RTL8238B (1044 B) at 0x0f8333") != NULL,
	      "scanner located unaligned RTL8238B at 0x0f8333 and ignored false signature");
	CHECK(strstr(out_buf, "stashed 1044 B (RTL8238B) from 0x0f8333 to 0x1f0000, verified OK") != NULL,
	      "stashed unaligned stock blob cleanly to 0x1f0000");
	CHECK(memcmp(&sim_flash[0x1f0000], img_b, len_b) == 0, "stashed bytes exact match");

	/* ---- Test 7: Dual-image stock flash (B + C) refuses to guess, explicit pick works ---- */
	printf("[test 7] dual-image stock flash disambiguation (rtl8238b / rtl8238c)\n");
	reset_sim(0x200000UL);
	memcpy(&sim_flash[0x0f8333], img_b, len_b);
	memcpy(&sim_flash[0x101005], img_c, len_c);
	poe_stash(POE_STASH_AUTO);
	CHECK(strstr(out_buf, "multiple PSE images found") != NULL && flash_erase_count == 0,
	      "auto mode refuses to guess when both RTL8238B and RTL8238C exist");
	out_reset();
	poe_stash(POE_STASH_8238C);
	CHECK(strstr(out_buf, "stashed 532 B (RTL8238C) from 0x101005 to 0x1f0000, verified OK") != NULL,
	      "`poe stash rtl8238c` selected and stashed RTL8238C");
	out_reset();
	poe_stash(POE_STASH_8238B);
	CHECK(strstr(out_buf, "stashed 1044 B (RTL8238B) from 0x0f8333 to 0x1f0000, verified OK") != NULL,
	      "`poe stash rtl8238b` replaced upper slot with RTL8238B");

	/* ---- Test 8: `poe info` reports both slots & `poe stash clear` wipes 0x1f0000 ---- */
	printf("[test 8] poe info slot reporting & poe stash clear\n");
	out_reset();
	poe_info_print();
	CHECK(strstr(out_buf, "flash slots: 0x060000=none, 0x1f0000=1044B(RTL8238B)") != NULL,
	      "poe info accurately reports both flash slots");
	out_reset();
	send_poe();
	CHECK(strstr((const char *)outbuf, "\"stashed\":true") != NULL,
	      "/poe.json reports stashed:true after poe stash");
	out_reset();
	poe_stash(POE_STASH_CLEAR);
	CHECK(strstr(out_buf, "cleared upper PSE slot 0x1f0000") != NULL, "poe stash clear confirmed");
	CHECK(sim_flash[0x1f0000] == 0xff && sim_flash[0x1f7fff] == 0xff,
	      "0x1f0000..0x1f7fff completely erased");
	CHECK(memcmp(&sim_flash[0x1fc000], factory_mac, 6) == 0 &&
	      sim_flash[0x1f8000] == 0xa5 && sim_flash[0x1f9000] == 0x5a,
	      "poe stash clear preserved 0x1f8000, 0x1f9000, and factory MAC at 0x1fc000");
	send_poe();
	CHECK(strstr((const char *)outbuf, "\"stashed\":false") != NULL,
	      "/poe.json reports stashed:false after poe stash clear");

	/* ---- Test 9: poe_apply() refreshes stashed state on boot ---- */
	printf("[test 9] poe_apply refreshes /poe.json stashed status on boot\n");
	reset_sim(0x200000UL);
	memcpy(&sim_flash[0x1f0000], img_c, len_c);
	poe_apply();
	send_poe();
	CHECK(strstr((const char *)outbuf, "\"stashed\":true") != NULL,
	      "poe_apply detects pre-existing valid 0x1f0000 image on boot");
	reset_sim(0x200000UL);
	poe_apply();
	send_poe();
	CHECK(strstr((const char *)outbuf, "\"stashed\":false") != NULL,
	      "poe_apply reports stashed:false when 0x1f0000 is empty");

	/* ---- Test 10: poe_pse_can_upload & poe_pse_verify_upper ---- */
	printf("[test 10] poe_pse_can_upload and poe_pse_verify_upper\n");
	reset_sim(0x100000UL);
	CHECK(poe_pse_can_upload() == 0, "poe_pse_can_upload refuses 1 MB flash");
	reset_sim(0x200000UL);
	CHECK(poe_pse_can_upload() == 1, "poe_pse_can_upload allows 2 MB flash");
	memcpy(&sim_flash[0x1f0000], img_c, len_c);
	CHECK(poe_pse_verify_upper() == 1, "poe_pse_verify_upper accepts valid 0x1f0000 image");
	send_poe();
	CHECK(strstr((const char *)outbuf, "\"stashed\":true") != NULL,
	      "/poe.json reports stashed:true after valid upload verify");
	sim_flash[0x1f0020] ^= 0x01;
	CHECK(poe_pse_verify_upper() == 0, "poe_pse_verify_upper rejects corrupt 0x1f0000 image");
	CHECK(sim_flash[0x1f0000] == 0xff && memcmp(&sim_flash[0x1fc000], factory_mac, 6) == 0,
	      "corrupt upload erased 0x1f0000 and preserved factory MAC at 0x1fc000");
	send_poe();
	CHECK(strstr((const char *)outbuf, "\"stashed\":false") != NULL,
	      "/poe.json reports stashed:false after corrupt upload cleared");

	printf("\nRTL8238 upper-flash PoE tests: %d checks, %d failed\n", tests_run, tests_failed);
	return tests_failed ? 1 : 0;
}
