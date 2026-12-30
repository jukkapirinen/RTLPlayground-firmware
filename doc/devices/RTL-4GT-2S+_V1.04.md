# POEPlus S604GTP-2SX-SL

RTL8372-based 4×2.5G PoE + 2×SFP+ switch.

Build with:

```
make MACHINE=S604GTP_2SX_SL
```

### Brands

| Brand | Type | Managed | PCB | Flash | Chip RTL |
|-------|------|---------|-----|-------|----------|
| POEPlus | S604GTP-2SX-SL | Web (stock) | Hasivo RTL-4GT-2S+ V1.04 | 2 MB | RTL8372 |


### What works

- All four 2.5GBASE-T RJ45 ports
- Both SFP+ cages with 10G modules (fiber with DDM, and a 10GBASE-T copper module)
- SFP module insert/remove detection on both cages
- Copper and SFP port LEDs, including activity
- Power LED (solid once booted)
- Factory MAC address read from `0x1FC000`
- PoE control & telemetry via Hasivo `HS104PTI` (`0x0d`) on HW I2C0 (`GPIO46`/`GPIO47`, no firmware blob required): dashboard PoE card, `/poe.json`, per-port on/off/reset, per-port protocol selection (`BT` 60 W / `HiPoE` 90 W / `AT` 30 W / `AF` 15.4 W, default Port 1 = `BT`, Ports 2–4 = `AT`), editable power budget (`poe budget`), link watchdog, 802.3af/at/bt Class 0–8 & V/mA/W/Wh reporting
- Per-port PoE LEDs via Hasivo `STC8` LED MCU (`0x4d`) on HW I2C0

### What does not work

- Reset button

### Hardware notes

- PoE daughterboard: `HS-4Port-2021 V1.01` with `HS104PTI` (1× 802.3bt/HiPoE + 3× 802.3at, 65 W budget in stock `0x1FC02C`)
- SPI flash: `U6` (`FM25Q16A`, 2 MB)
- Factory MAC: `0x1FC000` (`0x1FD000` holds model string `S604GTP-2SX-SL` / `HS72_V1.04`)

### Not tested

- 1G and 2.5G SFP modules
- The DUMB / WEB slide switch on the front panel

### Photos

Front panel

<img src="photos/RTL-4GT-2S+_V1.04/front.png" width="400" />

PCB, marked `Hasivo RTL-4GT-2S+ V1.04` with the PoE
daughterboard fitted over the RJ45 ports

<img src="photos/RTL-4GT-2S+_V1.04/pcb.png" width="600" />

### Port layout

| Front panel position | Physical port | Type   
|----------------------|---------------|--------
| RJ45 1               | 1             | Copper 
| RJ45 2               | 2             | Copper 
| RJ45 3               | 3             | Copper 
| RJ45 4               | 4             | Copper 
| SFP left             | 5             | SFP+   
| SFP right            | 6             | SFP+   
