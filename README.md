# Xiaomi S400 scale → BTHome (ESP32 hardware mod)

A small ESP32 board soldered into a **Xiaomi Mijia Body Composition Scale S400 (MJTZC01YM)**. It
listens to the scale's internal UART and broadcasts **weight and impedance** as unencrypted
[BTHome v2](https://bthome.io). Home Assistant picks that up with its built-in BTHome integration,
through any Bluetooth adapter or proxy. There is no Xiaomi cloud, no bind key and no app, and
measurements don't stop arriving after the scale has been offline for a while.

The scale contains two chips: a measuring MCU and a separate Xiaomi Bluetooth module. They talk
in plain text over a UART. The ESP only listens on that line. The Xiaomi module stays in place, so
the scale keeps working exactly as from the factory.

> **Everything in this repository was produced by an AI agent (Claude Code).** That covers the
> reverse engineering of the UART protocol from logic analyzer captures, the firmware, the
> documentation and the photo selection. A human did the physical work (opening the scale,
> soldering, wiring, standing on it) and made the decisions. Verify before you rely on it.

Tested on one unit with main board `YM-MS103-MainA-V0.4` (2022-12-07). Other production runs of
the S400 may use different boards.

## What you need

- A Seeed **XIAO ESP32-C6**. It sleeps at well below 1 mA, so the scale's AAA cells last.
- Thin wire (enameled or 30 AWG), a soldering iron, and some patience for reassembly.
- PlatformIO to build the firmware.

A classic ESP32 DevKit works for bench tests (`esp32dev` environment). In the scale it would
drain the batteries in days, because its LED, USB chip and regulator draw about 17 mA in sleep.

## Opening the scale

The scale is a plastic base with all the electronics, plus a glass top you stand on. Each of the
four corners has a load cell pad, held in the base by **six plastic clips**. They need a bit of
force; a guitar pick or plastic spudger is not enough. The pads were apparently assembled on the
plastic part with their wires first and then glued to the glass. Reassembly is fiddly because
the thin wires easily get trapped between plastic and glass, so route them carefully before
closing.

## The board

| Part | What |
|---|---|
| U2 | Chipsea CSU18M91 (LQFP48): weighing ADC, bio-impedance front end, runs the scale firmware |
| U5 | Xiaomi module MHCB05P-B (Realtek RTL8762C according to its FCC filing): BLE and encryption |
| Load cells | four 3-wire half bridges, soldered on the back side |
| Electrodes | FIL/FVL left foot (current/voltage), FIR/FVR right foot |
| Power | 3 × AAA, 3.3 V regulator U3 next to the module; `3V3_BLE` is always on |

![Component side](docs/img/component-side.jpg)

Six unlabelled round pads sit above the Chipsea. Two of them carry the UART:

![Pads above the Chipsea](docs/img/chipsea-pads.jpg)

To find which pad is which, put a logic analyzer on all six and power the scale on. Within the
first 3 s both UART pads show short bursts at 115200 baud. The Chipsea TX sends frames starting
with `0A`, the module TX frames starting with `A0`. A third pad goes high for about 0.5 s during
boot. The other three never toggled. The four test points next to the module (`3V3_BLE`,
`GND_BLE` and two unlabelled ones) were silent in operation, but `3V3_BLE` and `GND_BLE` are
handy for power.

![BLE module and test points](docs/img/ble-module.jpg)

The back side carries the LED display and the wire connections. Take a photo before you unsolder
anything. On this unit, left row top to bottom: FIR green, FVR yellow, load cell black/red/white,
load cell white/red/black, B+ red, RST red, GND black. Right row: B− black, load cell
black/red/white, load cell white/red/black, FVL yellow, FIL green.

![Wires left](docs/img/wires-left.jpg) ![Wires right](docs/img/wires-right.jpg)

## Wiring the XIAO ESP32-C6

| XIAO pin | Scale |
|---|---|
| D0 | Chipsea TX pad (frames `0A …`) |
| D1 | module TX pad (frames `A0 …`), optional, only logged |
| GND | `GND_BLE` |
| 3V3 | `3V3_BLE` |

**Never connect 3V3 while the XIAO is on USB.** Two regulators would then feed each other.
Flash first, unplug USB, then connect 3V3. Plugging the board in can briefly dip the scale's
rail and make it reboot. That is harmless, and once running the regulator handled the ESP's
transmit peaks without trouble.

Measured on the bench at 4.5 V: the scale alone draws about 40 mA with the display on and about 0
when idle. With the XIAO asleep the idle current stays below the resolution of a 3-digit bench
supply, and the XIAO draws about 80 mA for a moment while it transmits.

## Protocol (Chipsea ↔ Xiaomi module)

UART 115200 8N1, 3.3 V, idle high. Frame: `hdr len cmd data… chk`. `len` is the total number of
bytes, and `chk = 0xFF − (sum of all bytes before it) mod 256`.

| Direction | Frame | Meaning |
|---|---|---|
| Chipsea → module | `0A 06 0A 00 02 E3`, `0A 05 04 00 EC`, `0A 05 10 00 E0` | handshake after power-on, and about every 60 s while awake |
| module → Chipsea | `A0 05 04 00 56`, `A0 05 0A 00 50`, `A0 05 0A 01 4F`, `A0 05 10 00 4A` | handshake answers |
| Chipsea → module | `0A 08 02 w3 w2 w1 w0 chk` | live weight, uint32 big-endian, 0.1 kg, every ~0.72 s while loaded |
| module → Chipsea | `A0 05 02 01 57` / `A0 05 02 08 50` | ack per weight frame (01 = load on, 08 = ≈ 0) |
| Chipsea → module | `0A 08 01 h1 h0 l1 l0 chk` | impedance at the end of a barefoot weighing: two uint16 big-endian in 0.1 Ω, the first about 50 Ω higher |
| Chipsea → module | `0A 05 08 01 E7` | session end, about 7 s after stepping off |

Examples: `0A 08 01 10 0E 0E 1A A6` → 411.0 Ω and 361.0 Ω, `0A 08 01 0F FA 0E 06 CF` → 409.0 Ω and
359.0 Ω. The stock Xiaomi integration had reported 403 / 354 Ω (impedance / impedance low) for the
same person. No heart-rate frame has been seen so far. If the scale is loaded within about 30 s
of power-on, it takes the load as zero.

## Firmware

`firmware/` is a PlatformIO project for the Arduino core. Build and flash with
`pio run -t upload`, environment `xiao_c6` by default. If the XIAO is already asleep, hold B, tap
R and release B to enter the bootloader.

What it does:

- It sleeps in deep sleep, with wake on D0 going low: the first start bit from the Chipsea wakes
  it, and the first frame normally still gets through. It goes back to sleep 20 s after the last
  frame, or 5 s after the session end.
- For each weight frame it sends a BTHome v2 advertisement with packet id and mass (object 0x06,
  0.01 kg). The weight sent is the average of three readings in a row within 0.2 kg, else the
  latest reading.
- Any other non-handshake frame is attached as BTHome raw (object 0x54). In practice that is the
  impedance frame.
- It logs every frame on USB serial (115200) while awake.

## Home Assistant

The device shows up as "BTHome sensor XXXX" and can be added with one click. You get a weight
sensor and a raw sensor. The two impedances can be decoded from the raw sensor with template
sensors; adjust the entity id to yours:

```yaml
template:
  - sensor:
      - name: "Scale impedance"
        unit_of_measurement: "Ω"
        state_class: measurement
        state: >
          {% set r = states('sensor.bthome_sensor_xxxx_raw') %}
          {% if r | length == 16 and r[:6] == '0a0801' %}{{ (r[6:10] | int(base=16)) / 10 }}
          {% else %}{{ this.state if this.state not in ['unknown', 'unavailable'] else none }}{% endif %}
      - name: "Scale impedance low"
        unit_of_measurement: "Ω"
        state_class: measurement
        state: >
          {% set r = states('sensor.bthome_sensor_xxxx_raw') %}
          {% if r | length == 16 and r[:6] == '0a0801' %}{{ (r[10:14] | int(base=16)) / 10 }}
          {% else %}{{ this.state if this.state not in ['unknown', 'unavailable'] else none }}{% endif %}
```

Body composition (fat, water, muscle and so on) is not computed here. Integrations such as
[bodymiscale](https://github.com/dckiller51/bodymiscale) can derive it from weight and impedance.

## License and disclaimer

MIT, see [LICENSE](LICENSE). Opening the scale voids its warranty. You do this at your own risk.
