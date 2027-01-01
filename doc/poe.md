# PoE on RTL837x switches (Realtek RTL8238B / RTL8238C)

Many RTL8372/RTL8373 PoE switches power their ports with a Realtek RTL8238B or RTL8238C PSE controller. The PSE has no flash of its own. At every power-on, the switch firmware uploads a firmware image to it over I2C. Without that upload, the ports stay unpowered. This is why PoE goes dead after the switch is flashed with RTLPlayground and the stock firmware is gone.

RTLPlayground performs the same upload. The image itself is Realtek code, so it is not part of this repository. You extract it from your switch's own OEM firmware with `tools/poe/extract_pse_image.py`, and the build embeds it into your image.

## Quick start

**Who this is for:** you run, or want to run, RTLPlayground on a PoE switch from the list below, and you want its PoE ports to power devices (cameras, access points, a Raspberry Pi…). Without this, PoE stays off under RTLPlayground: the ports pass data but give no power.

**Supported switches**

| Switch | Board (silkscreen) | PoE chip | Machine name | Extraction option |
|---|---|---|---|---|
| Horaco ZX-AFGW-SWTG218ANS-150 | PCB-AFG-SWTG118ANS-V1.2-17459 | RTL8238B | `HORACO_ZX_AFGW_SWTG218ANS_150` | `--use rtl8238b` |
| keepLiNK KP-9000-9XHPML-X | 2M-PCB51-ML-V1.1 / V1.2 | RTL8238B / RTL8238C | `KEEPLINK_KP_9000_9XHPML_X` | `--use rtl8238b` or `--use rtl8238c` |

Other switches with an RTL8238B/C can be added (section 1). Both RTL8238B and RTL8238C have been verified on hardware.

**What you need**

- A computer that can build RTLPlayground (Linux, or Docker on any system; see the README).
- The **original (OEM) firmware file of your switch**, as offered by the vendor or seller, or a backup of the switch's flash made before installing RTLPlayground. The PoE controller's firmware is inside it. RTLPlayground cannot ship that part: it belongs to Realtek, so you take it from your own copy.
- A way to install the firmware: the RTLPlayground web interface if the switch already runs it, otherwise as described in the README.

**Steps**, from the root of your RTLPlayground folder:

1. Extract the PoE firmware from your OEM file (put the path to your file, keep the quotes if it contains spaces):
   ```
   python3 tools/poe/extract_pse_image.py "/path/to/your/oem_firmware.bin" --use rtl8238b
   ```
   It should report `checksum OK  known image` and write `stock_fw/pse_image.bin`.
2. Set your switch's address and password in `config.txt` (see the README).
3. Build:
   ```
   make MACHINE=HORACO_ZX_AFGW_SWTG218ANS_150
   ```
   The output must contain `Data inserted at 0x60000`. If it says `WARNING: stock_fw/pse_image.bin missing`, step 1 did not work.
4. Install `output/rtlplayground.bin`, for example on the firmware update page of the web interface.
5. Check: the dashboard shows a **PoE** card with "PSE firmware loaded", and the powered devices start. The Ports page has a PoE column to switch each port on or off.

### Questions

**Will my devices lose power when I update the firmware?** No: an update from the web interface reboots the switch without cutting power, and the PoE controller keeps running. They only restart when the switch itself is powered off and on, as with the original firmware.

**What if I use the wrong file?** Nothing is damaged. The PoE controller has no flash and keeps nothing: if the image is wrong, it is refused and PoE stays off until you build with the right one. The extraction tool also checks the file before writing anything.

**I don't have the OEM firmware file.** Ask the seller or the vendor, or look for the firmware of your exact model and version. Without it, PoE cannot be enabled. Please do not post or ask for the image itself in issues: share the SHA-256 the tool prints instead.

**How do I turn PoE off?** On the Ports page, switch the ports off and save the configuration. To remove PoE support entirely, install a build without `stock_fw/pse_image.bin`: PoE stops at the next power-off.

**Something does not work.** See section 7, and include the output of `poe info` and `poe status` (console or `/cmd`) when you report it.

The sections below are the reference: how it works, other switches, and details for developers.

## 1. Check that your switch uses this PSE

- For the switches in the Quick start table the chip is known. For another board, open the case and read the marking on the PoE controller, usually near the port magnetics: `RTL8238B` or `RTL8238C`.
- Boards supported so far: the PCB files in `machine/pcb/` that define `POE_CHIP_RTL8238`. Their `.poe` entry gives the I2C addresses (0x20/0x21), the port count and the power budget.
- The driver has been tested on an RTL8238B board (ZX-AFGW-SWTG218ANS-150, PCB AFG-SWTG118ANS V1.2). RTL8238C boards use the same upload sequence in the OEM firmware, but have not been tested with this driver yet. Reports are welcome.

## 2. Get the OEM firmware

Any of these works:

- The vendor's update file for your model, as offered on the vendor's site or by the seller (for example `..._V100.9.9_ZX-AFGW-SWTG218ANS_1018.bin`).
- A dump of the switch's SPI flash, made before flashing RTLPlayground (with a SOIC clip and a programmer, or one saved earlier).

The tool finds the image by its header, so the file layout and the firmware version do not matter. Many OEM firmwares carry both a B and a C image and pick one at run time.

The OEM file can be anywhere on your disk; the tool takes its path as an argument. If you build with Docker, only the repository is visible inside the container, so put the file in `stock_fw/` (create the folder if needed). `.gitignore` excludes `stock_fw/*.bin`, so neither the OEM file nor the extracted images can be committed by mistake.

## 3. Build procedure

Steps 3.1 to 3.4 run from the root of your RTLPlayground clone. The build prerequisites and the SDCC toolchain are the same as for any RTLPlayground build: see the README.

### 3.1 Find your machine name

Your board's PCB file needs PoE support: `#define POE_CHIP_RTL8238` at the top and a `.poe` entry (see `machine.h`). To list the PoE PCB files and the machine names that use them:

```
for f in $(grep -l 'define POE_CHIP_' machine/pcb/*.c); do
  jq -r --arg p "$(basename "$f" .c)" '.[] | select(.pcb == $p) | .machine' machine/machines.json
done
```

`<NAME>` is one of the machine names printed, for example `HORACO_ZX_AFGW_SWTG218ANS_150`. If your board is not listed, PoE support has to be added to its PCB file first.

### 3.2 Extract the PSE image

```
python3 tools/poe/extract_pse_image.py /path/to/oem_firmware.bin --use rtl8238b
```

Use `--use rtl8238c` if your controller is an RTL8238C (step 1). This writes `stock_fw/pse_image.bin`, the file the build embeds. Details and sample output are in section 4.

Check that it is there:

```
ls -l stock_fw/pse_image.bin
```

The size must be 21164 bytes for the known RTL8238B image, 8028 bytes for the known RTL8238C image.

### 3.3 Build

```
make MACHINE=<NAME>
```

With Docker, run the extraction and the build in the container:

```
docker build -t rtlplayground-dev .
docker run --rm -v $(pwd):/workspace rtlplayground-dev \
  python3 tools/poe/extract_pse_image.py stock_fw/oem_firmware.bin --use rtl8238b
docker run --rm -v $(pwd):/workspace rtlplayground-dev make MACHINE=<NAME>
```

For a machine whose PCB file defines `POE_CHIP_*`, the Makefile embeds `stock_fw/pse_image.bin` at 0x60000 in the 512 KB image (another file can be given with `PSE_IMAGE=path/to/image.bin`). The Makefile then limits the web UI to the space below 0x60000.

Check the build output. If the image was not found, it prints:

```
WARNING: stock_fw/pse_image.bin missing - PoE firmware NOT embedded, PoE will stay off
```

The firmware still builds and runs, but without PoE. Extract the image and run `make` again.

The result is `output/<NAME>/rtlplayground-v<version>-<git>-<NAME>.bin`, also linked as `output/rtlplayground.bin`.

### 3.4 Flash

The PSE image is part of the firmware image, so it is installed with it whatever the method:

- from a running RTLPlayground, with the firmware update page of the web UI;
- directly to the flash chip with a SOIC clip and a programmer;
- from the OEM firmware, through the installer (`make -C installer`, see the README). This path has not been tested with PoE yet.

An update from the web UI reboots the switch without cutting its power, like the `reset` command: the PSE keeps running, the new firmware finds it running and keeps it, and the powered devices stay up (section 5). After flashing with a clip, the switch starts from power-off, so the image is uploaded and the PoE devices start with it.

### Keeping the PSE image in upper flash (`poe stash`, >= 2 MB flash)

On switches with a 2 MB (or larger) SPI flash, `0x1F0000–0x1F7FFF` (32 KiB) sits above the Web UI OTA staging area (`0x080000–0x0FFFFF`) and safely below the vendor/factory MAC sectors (`0x1F9000–0x1FFFFF`). RTLPlayground checks `0x060000` first, and if empty falls back to `0x1F0000` (after verifying the container header and full 32-bit zero-sum checksum).

This lets you keep the vendor PSE blob in upper flash once and install **blob-free** RTLPlayground firmware updates from then on:

1. Either boot once with `stock_fw/pse_image.bin` embedded at `0x060000`, **or** flash a blob-free RTLPlayground image into `0x000000–0x07FFFF` while the upper half of the stock OEM image still sits in `0x080000–0x1EFFFF` (before any Web UI OTA update erases `0x080000–0x0FFFFF`).
2. Run `poe stash` (or `poe stash rtl8238b` / `poe stash rtl8238c` if the stock flash holds both images). It validates the full 32-bit checksum, copies the image to `0x1F0000`, and verifies it byte-for-byte.
3. Run `poe info` to confirm `0x1f0000=...`, and `poe load` if PoE was not yet running. Future Web UI updates using blob-free builds will preserve `0x1F0000` and keep PoE working across cold starts.

To erase the upper-flash slot, run `poe stash clear`.

#### Web UI OTA stash guard & PSE upload (`POST /poe_pse`)

On RTL8238B/C boards, `/poe.json` reports `"stashed": true|false` (verified directly from `0x1F0000` on boot and after `poe stash` / `poe stash clear`). Before uploading a 512 KiB firmware image in the **Firmware** tab, the Web UI checks whether the new image contains an embedded PSE container at `0x060000`; if not and `"stashed"` is `false`, upload is blocked until you either click **Stash PSE now** (`poe stash`) or **Upload PSE / stock .bin** (which accepts an extracted `pse_image.bin` or a raw OEM dump, validates the 32-bit checksum, and uploads the container to `0x1F0000` via `POST /poe_pse` — also callable with `curl -b cookies.txt -F "uploadedfile=@pse_image.bin;type=application/octet-stream" http://<switch-ip>/poe_pse`). Non-PoE and HS104 switches skip this check.

### Changing the PSE image later

Run step 3.2 again, then `make MACHINE=<NAME>`: the build re-embeds the image when `stock_fw/pse_image.bin` is newer than the firmware file. After flashing, the running PSE keeps its old image until the next cold boot (power off and on), or until the `poe load` command, which uploads it at once and power-cycles every powered device.

## 4. The extraction tool

```
python3 tools/poe/extract_pse_image.py OEM_FILE [OEM_FILE ...] [--use rtl8238b|rtl8238c]
```

The tool:

- lists every image found, with its offset, chip, size and SHA-256;
- checks each image's checksum (the container's 32-bit little-endian words sum to zero);
- marks each image as a known one or as a new one;
- writes `stock_fw/pse_rtl8238b.bin` and/or `stock_fw/pse_rtl8238c.bin`;
- with `--use`, also copies the chosen one to `stock_fw/pse_image.bin`.

Example with the V200.1.30 firmware of the ZX-AFGW-SWTG218ANS:

```
...V200.1.30_ZX-AFGW-SWTG218ANS_0302.bin: 1029076 bytes, 2 PSE image(s)
  0x00e72f8  rtl8238b  (id 0x000f)  21164 bytes  checksum OK  known image
             sha256 95d687e2a03d2d916a72319385eea67f030022df9b374059b12e7042b58cc5c1
  0x00ec5a4  rtl8238c  (id 0x000b)   8028 bytes  checksum OK  known image
             sha256 401d91bd543feb573ef9ecb99644c456c6f382cecbfcc346ffe89ea4f0d5676b
```

Other options: `--list` only lists; `-o DIR` writes elsewhere; `--force` replaces existing files with different content; `--selftest` checks the parser without any firmware.

So far the same two images have been found in every firmware examined:

| Chip     | Size    | SHA-256 (first 16 hex) | Found in |
|----------|---------|------------------------|----------|
| RTL8238B | 21164 B | `95d687e2a03d2d91`     | ZX-AFGW-SWTG218ANS V100.9.9 and V200.1.30, keepLink KP-9000-9XHPML-X-AC V100.9.5 |
| RTL8238C | 8028 B  | `401d91bd543feb57`     | ZX-AFGW-SWTG218ANS V200.1.30, keepLink KP-9000-9XHPML-X-AC V100.9.5 |

If the tool reports a new image with a good checksum, it will most likely work too. Please report it (vendor, model, firmware version, chip and hash) so it can be added to the list.

If no image is found, the firmware may not drive a Realtek PSE (another PSE vendor, or PoE managed in hardware), or the file is compressed or encrypted.

### Container format

As seen in all files so far, little-endian:

| Offset | Size  | Content |
|--------|-------|---------|
| 0      | 2     | `00 00` |
| 2      | 2     | `39 82` signature |
| 4      | 2     | chip ID: `0x000f` RTL8238B, `0x000b` RTL8238C |
| 6      | 4 × 2 | section lengths |
| 14     | 2     | `00 00` |
| 16     | …     | sections, then a 4-byte trailer that makes the container's 32-bit words sum to zero |

Total length = 16 + sum of the section lengths + 4.

## 5. Check that it works

On a cold boot, the serial console shows:

```
PoE: PSE image 21164 bytes, OK, uploading
PoE: download status ... => ACCEPTED
PoE: ports enabled, mask 0x...
```

On a warm reboot (`reset`), the PSE keeps power and keeps running, so the upload is skipped and powered devices are not power-cycled:

```
PoE: PSE firmware already running, kept (no power cycle)
```

Without a serial console, send `poe info` and `poe status` over HTTP to the `/cmd` endpoint; the answer comes back in the response.

## 6. Use

Console and `/cmd` commands:

| Command | Effect |
|---------|--------|
| `poe status` | per-port admin state, power, class, voltage, current |
| `poe info` | image and boot diagnostics |
| `poe port N on\|off` | enable or disable PoE on port N |
| `poe port N reset` | power-cycle port N |
| `poe budget <1-999>` | set runtime total PoE power budget in watts |
| `poe watchdog N <1-40\|off> [link\|rx]` | power-cycle port N when it is powered but has had no Ethernet link (`link`, default) or no RX frames (`rx`, includes link-down) for that many minutes |
| `poe global on\|off` | all ports |
| `poe load` | force a new upload (power-cycles every powered device) |
| `poe stash [rtl8238b\|rtl8238c\|clear]` | copy a validated PSE image from `0x060000` (or scan `0x080000–0x1EFFFF`) into preserved upper slot `0x1F0000` on >= 2 MB flash, or clear it |
| `poe poll on\|off` | periodic host poll of the PSE, off by default |

The web UI shows a PoE box on the dashboard (budget, total power, per-port state) and PoE controls on the Ports page (enable, reset, power budget, and per-port watchdog timeout + `Link`/`RX` mode). Settings are saved with the configuration as `poe port N off`, `poe budget <W>`, and `poe watchdog N M [rx]` lines.

- **`link` mode** (default): power-cycles only when the port is drawing PoE power while its Ethernet link is down. Safe for quiet/idle PoE devices that may not send frames for several minutes.
- **`rx` mode**: power-cycles when the port is drawing PoE power and receives zero RX frames for the configured interval (which also covers link-down). Useful for active devices like IP cameras or access points that can hang while keeping their Ethernet link up. Works across any VLAN without needing IP/ping reachability from the management VLAN.

## 7. Troubleshooting

| Console output | Likely cause |
|----------------|--------------|
| `NOT FOUND or invalid at 0x60000` | `stock_fw/pse_image.bin` was missing at build time, or is not a PSE image. |
| `0xf4 NACK` or `no ACK from PSE address` | Wrong I2C pins or addresses in the board's `.poe` entry, or no PSE on this board. |
| `=> REJECTED` | The image does not match the chip: an RTL8238C image on an RTL8238B, or the reverse. Check the marking and rerun the tool with the other `--use`. |
| Ports power the wrong devices | Channel order differs from port order on this board. Set `ch_rev` in the board's `.poe` entry. |

## 8. Standalone I2C PSEs (Hasivo HS104PTI / HS104PBI)

Boards with a standalone Hasivo `HS104PTI` / `HS104PBI` PSE (`#define POE_CHIP_HS104`) keep their own firmware internally and require **no** vendor firmware extraction or embedding — build directly with `make MACHINE=<NAME>`.

| Switch | Board (silkscreen) | PoE chip | Machine name |
|---|---|---|---|
| POEPlus S604GTP-2SX-SL | Hasivo RTL-4GT-2S+ V1.04 | HS104PTI + STC8 LED MCU | `S604GTP_2SX_SL` |
| Hasivo S1100WP-8GT-1SX-SE / keepLiNK KP-9000-9XHPML-X (V1.05) | Hasivo S1100W-8GT-1SX_SE V1.05 | 2× HS104PTI (`0x0d`, `0x15`) | `HASIVO_S1100WP_8GT_1SX_SE` |

Additional console/config commands supported on `POE_CHIP_HS104`:

- `poe proto <port> <bt|hipoe|at|af>` — select per-port PSE protocol mode (`BT` 60 W, `HiPoE` 90 W, `AT` 30 W, `AF` 15.4 W); also editable on the Ports tab and shown as the **Type** column on the dashboard.
- `poe load` — re-probes the PSE over hardware I2C without uploading firmware.

## Licence

The PSE images are Realtek firmware, distributed inside the vendors' switch firmware. Do not commit them to this repository or attach them to issues. Share the SHA-256 instead, which the tool prints.
