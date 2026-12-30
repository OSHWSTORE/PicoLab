# Pico.Lab - Web-GUI Embedded Multitool

![License](https://img.shields.io/badge/license-GPL--3.0-blue.svg)
![Microcontroller](https://img.shields.io/badge/MCU-RP2040%20%7C%20RP2350-red.svg)

<a href="https://www.youtube.com/watch?v=0kItmMn9lGs">
  <img src="images/picolab.jpg" width="600" alt="Pico.Lab YouTube Video">
</a>

## Overview

Pico.Lab is an open-source embedded bring-up tool built around the Raspberry Pi RP2350 microcontroller. It offers an easy-to-use, window-based web user interface directly served from on-device flash over a virtual USB Ethernet link. No host software or drivers are required - just plug it in and open your browser. The interface provides a 4-channel scope, an 8-channel logic analyzer, and an adjustable power supply with real-time monitoring. It also integrates GPIO control, a data logger, and bus masters for UART, SPI, and I2C communication.

## Features

*   **Easy to use**: A fast and intuitive window-based user interface lets you control all the integrated tools easily. It supports multitasking across its tools, windows-resizing and customization. For automation you can use the integrated CLI via the virtual COM port.
*   **Offline web interface**. The board serves the UI, editor and fonts from flash over USB Ethernet. Open it in a browser without installing a desktop application.
*   **Integrated tools**: The firmware enables the Raspberry Pi Pico to become a multi-functional instrument for analog and digital debugging. The following tools are implemented so far:
    *   **Oscilloscope**: 4-channel analog capture with configurable timebase, voltage scaling, trigger settings, and continuous/single-shot modes. Utilizes overclocked ADC (192MHz) and DMA for high-speed continuous streaming for a bandwidth of around 400 kHz.
    *   **GPIO Control**: Directly read, write, and configure the 8 GPIO pins. Supports input/output modes, Pull-up configuration, and PWM control.
    *   **Data Logger**: Long-term, slow-rate sampling of both analog and digital pins with direct `.csv` export functionality.
    *   **Logic Analyzer**: 8-channel digital capture (D1–D8) capable of capturing at up to 100 MS/s. Features adjustable timebases, edge triggering, and Run-Length Encoding (RLE) compression for high-speed transmission. Integrated decoders for UART, I2C and SPI.
    *   **UART Terminal**: Serial bridge for interacting with target devices. Includes baud rate configuration, CR/LF ending controls, and live TX/RX logging with ANSI SGR colors (including ESP32 logs). It displays logs and supports a subset of terminal escape sequences.
    *   **SWD Debug Probe**: CMSIS-DAP v1 probe (SWD only) for debugging and flashing an external target, for example with probe-rs, while the USB network and serial interfaces remain available.
    *   **Power Supply Controller**: Real-time control and monitoring of voltage/current rails (5V, 3.3V, and an adjustable 0.8–5.0V output). Live telemetry graphing for current draw and voltage levels. Only available when using the Pico.Lab board.
    *   **I2C & SPI Masters**: Dedicated bus tools to scan for I2C devices, configure bus baud rates, and execute raw read/write transactions.
    *   **AI agents**: A built-in MCP server and a JSON API let AI agents and scripts use the board, within limits you set.

The Data Logger keeps recordings in the browser until its window is closed or
the page is reloaded; export them before leaving. Its CSV `Status` column marks
samples taken without fresh device telemetry as `disconnected`, with missing
measurements left empty. The browser I2C and SPI tools accept hexadecimal byte pairs with optional
spaces and support up to 128 transmit or receive bytes per operation.
The top bar shows an estimated free heap and the proportion of core 0 loop time
spent in task handlers. The latter includes polling, waits and interrupts and
excludes core 1, so it is not overall CPU utilization. The heap estimate excludes
reserved stacks and does not guarantee a single allocation of that size. Values
are hidden when telemetry is stale.

### Browser automation

Open **Automation** from the Pico.Lab menu to write and run JavaScript using
`await`. Built-in examples, API snippets, and a syntax check are available in
the editor. The [full API guide](firmware/html/automation-api.txt) can be opened
from the window and shared with an AI. **Save script** and **Save as** keep
named scripts in this browser; **Import** and **Export** use `.js` files.
CSS hexadecimal and single-line RGB/HSL literals in strings or comments have
an inline swatch. Click it for 18 preset colors or the built-in RGB sliders and
hex input; existing transparency is preserved. The picker may rewrite RGB/HSL notation
as hex or RGB. The offline editor uses [CodeMirror 5.65.16](https://codemirror.net/5/),
distributed under its [MIT license](firmware/html/codemirror-license.txt).
The interfaces a script calls are selected under **Reserve** automatically and
held while a run or scheduled task is active. Automation in another tab or
browser cannot start while it needs one of them; manual controls in other tabs
and the serial CLI are not blocked.
**Schedule** runs the current script once after the specified delay, or repeats
it after each run finishes and the delay has elapsed. Runs never overlap; an
error stops the schedule. **Stop** cancels the timer and terminates the script,
but cannot undo a hardware command already sent.

With **If stopped early…** selected (the default), Stop, a script error, a closed
page or a lost connection sets the pins the script drove to input, and turns ADJ
off if the script changed a power setting. The firmware does this itself about
6 seconds after a page crashes or loses its connection. A script that finishes
normally keeps its outputs.

`record({ ... })` adds a row of results; **Download data** saves them as CSV.

Scripts can create draggable floating dashboards using `dashboard.create`.
Built-in value, gauge and history chart styles are available, as well as custom
HTML/CSS layouts with data-bound fields. Select **Dashboard styles (simulated)**
for an example that needs no hardware, or **Power telemetry dashboard** for
live readings. Schedule an example repeatedly to refresh it. Dashboards retain
their last value after stopping and close with the Automation window. Their HTML
and CSS are trusted code; see the API guide for lifecycle and safety details.
The title-bar pin keeps a dashboard above other Pico.Lab windows in the same
page. Scripts can set `pinned: true` and `resizable: false` with explicit window
dimensions; CSS controls content alignment. Try **Pinned compact dashboard
(simulated)** for an example.

Dashboard CSS can use the offline fonts `"DSEG7 Classic"`, `"DSEG14 Classic"`,
and `"Roboto Mono"`; choose **Dashboard font samples** to preview them. They
are distributed under SIL Open Font License 1.1 (not public domain). The
included licenses and copyright notices are
[DSEG](firmware/html/dseg-license.txt) and
[Roboto Mono](firmware/html/roboto-mono-license.txt). Sources:
[DSEG v0.46](https://github.com/keshikan/DSEG/releases/tag/v0.46) and
[Roboto Mono](https://github.com/google/fonts/tree/main/ofl/robotomono)
(Latin WOFF2 from Google Fonts v31). Unsupported characters fall back to the
next CSS font; DSEG7 letters are seven-segment approximations.

Tasks run only while the page and Automation window remain open. Tasks do not resume after reload;
bus errors, including timeouts during a disconnect, stop the schedule. Scripts
execute with the page's origin permissions: **run only code you trust**.

The following examples show independent calls. Run only the sections that match
your wiring. The GPIO example drives D1 high and the power example enables ADJ
at 3.3 V with a 500 mA current limit. Check the target ratings first.

```js
await uart.setup(115200);
await uart.write("hello\r\n");
const reply = await uart.exchange("AT\r\n", "OK", 2000);
const line = await uart.readUntil("\n", 2000);   // listen without sending
const text = await uart.read(1000);              // whatever has arrived
await uart.clear();                              // discard unread text

await i2c.setup(100000);
const addresses = await i2c.scan();              // numeric addresses
await i2c.write(0x3c, "00 FF");
const bytes = await i2c.read(0x3c, 2);          // hex string
const value = await i2c.writeRead(0x3c, "00", 2);

await spi.setup(1000000);
await spi.write("9F");
const id = await spi.writeRead("9F", 3, 0);     // TX hex, RX length, pad byte
const rx = await spi.read(2, 0xff);

await gpio.mode("D1", "out");
await gpio.write("D1", 1);
const level = await gpio.read("D1");             // includes the write above
const volts = await analog.read("A1");           // V, latest telemetry
await power.setEnabled(false);                   // Pico.Lab adjustable rail only
await power.setVoltage(3.3);
await power.setCurrentLimit(500);               // mA
await power.setEnabled(true);
const measurements = await power.read();         // latest telemetry
const panel = await dashboard.create({
    id: "voltage", title: "ADJ voltage", type: "gauge", unit: "V", min: 0, max: 5
});
await panel.update(measurements.voltageAdj);

await sleep(1000);                               // milliseconds
record({ volts, level });                        // row for Download data
await every(1000, async () => {                  // steady interval
    log(await analog.read("A1"));
    return false;                                // stop; omit to continue
});
log(reply, addresses, bytes, value, id, rx, level, measurements);
```

I2C addresses are numeric values `0x08`–`0x77`; TX data is a hex string of up
to 128 full bytes, optionally separated by spaces. RX length is 1–128 bytes for
I2C and 0–128 for SPI. The SPI padding argument is an integer byte (default
`0`). Bus calls default to 100 kHz I2C and 1 MHz SPI when not configured.
Await calls in sequence; manual tools share the same hardware and may change its
configuration. Avoid using another browser or serial CLI for the same bus while
automation runs.

UART functions send UTF-8 text. `uart.exchange` listens for the expected text
in the shared receive stream until its timeout (1–60000 ms), so unrelated UART
traffic may also match. Automation sends are limited to 512 UTF-8 bytes; the
firmware accepts at most 2047 bytes per UART POST and rejects a busy or
insufficient transmit buffer. Acceptance does not confirm delivery to the target.
If a request fails mid-transfer, some bytes may already have been transmitted.

Up to four live connections (for example browser pages) can receive data
concurrently; slow connections may be disconnected and reconnect. A page
joining during a logic capture waits for the
next complete capture. Pages still share device configuration, and only
automation scripts coordinate hardware access between them.

The device refuses commands from other websites. Browser requests need the
`X-PicoLab` header, which the Pico.Lab page sends itself, so opening a command
URL in the address bar does not work; programs such as `curl` do not need it.

### AI agents and HTTP API

The board is an MCP server (Streamable HTTP), so AI agents can use it without
extra software on the computer. To connect Claude Code, run:

```bash
claude mcp add --transport http picolab http://192.168.7.1/mcp
```

If macOS reports `ECONNREFUSED` although the web page opens, check that the agent's
program is allowed under **System Settings → Privacy & Security → Local
Network**.

Other MCP clients need the address `http://192.168.7.1/mcp`. The MCP client needs network access to the board over USB Ethernet.

| Tool | Purpose |
|---|---|
| `get_state` | Read pins, analog inputs, power, bus settings and limits at once |
| `configure_pins` | Set D1–D8 to input, output or PWM |
| `set_power` | Set and switch the adjustable supply (Pico.Lab board only) |
| `measure` | Average, minimum and maximum of channels over a time |
| `i2c`, `spi`, `uart` | Talk to a connected device |
| `make_safe` | Turn off unreserved ADJ and set permitted, unreserved pins to input |

The MCP server publishes its tool descriptions. The [tool definitions](firmware/html/agent-tools.json)
list the available arguments and their limits. `make_safe` skips pins held by the
debug probe or excluded by the agent settings, and leaves interfaces reserved by
browser automation unchanged.

The optional [Pico.Lab skill](skills/picolab/SKILL.md) covers board bring-up,
I2C and SPI device identification, UART setup and troubleshooting. To install
it for Claude Code, run the following from the repository root.

```bash
mkdir -p ~/.claude/skills
cp -R skills/picolab ~/.claude/skills/
```

Scripts can use the same tools with plain JSON. `GET /api/v1` describes them:

```bash
curl http://192.168.7.1/api/v1/get_state
# This enables ADJ. Check the wiring and target ratings first.
curl http://192.168.7.1/api/v1/set_power -d '{"enabled": true, "voltage": 1.8, "current_limit_ma": 100}'
curl http://192.168.7.1/api/v1/i2c -d '{"action": "scan"}'
```

Each reply contains the result and `"ok": true`, or `"ok": false` and an `error`
with a `code`, a `message` and usually a `hint`. Values outside the allowed
range are refused, never changed to the nearest allowed one.

**Limits.** By default agents can set the adjustable supply to at most 3.3 V and
500 mA and use all eight pins. Change this in the web page under
**Settings → AI agents**; the board keeps it after a restart. Agents can read
the limits, but their tools cannot change them. The limits prevent mistakes and
are not a security barrier: they do not apply to the web page, the serial CLI
or a program that sends the web page's own commands.

**Logic voltage.** On the Pico.Lab board D1–D8, I2C, SPI and UART work at the
voltage connected to VTAR (J4 pin 1). Connect it first: without it no signal
passes, and neither you nor an agent gets an error from the pins.

**When an agent disappears.** If no agent has called a tool for 10 minutes, the
outputs that agents switched on go off: ADJ is switched off and the pins become
inputs. Outputs you set on the web page, in the serial CLI or with a script stay
as they are, and so does an agent's output once you change it yourself. An
output reserved by a running automation script goes off after the script ends.
The next reply tells the agent what was switched off. Change the time in the
same settings; 0 keeps outputs on.

**Watch and stop agents.** While an agent is active or has outputs on, the top
bar of the web page shows it with a **Stop** button. Stop switches off the
outputs that agents switched on and refuses all their tools except `get_state`,
`measure` and `make_safe` until you choose **Allow agents**. A restart of the
board also allows them again. **AI Agents** in the start menu lists the latest
calls with their arguments and errors. The list is lost at a restart. Like the
limits, Stop applies only to `/mcp` and `/api/v1`.

Interfaces reserved by a running automation script
are refused to agents, and `make_safe` leaves them alone. Manual use of the web
page reserves nothing, so do not use the same interface there and with an agent
at once.

### Command slots

The UART, I2C and SPI windows each have eight browser-local command slots.
Open **Command slots** to show a separate movable, resizable window without
changing the tool's log area. Enter the command and settings in the tool,
choose **Save operation** for I2C/SPI, and select an empty slot to save.
On small displays the window may overlap other controls; move or resize it as
needed. Click a saved slot to send it.
Use **Edit** to name it, set its own repeat interval, load it back into the
tool inputs (overwriting those inputs), replace it from the current inputs, or
clear it. Existing slots without an interval default to one second. **Repeat** sends immediately, then
waits the saved interval after each completed send; **Stop** ends it. Only one
slot per tool can repeat, and a repeating slot must be stopped before changing
or clearing it. Closing the slot window leaves a repeat running; its status and
**Stop** button remain in the tool. Repeats stop on errors or when the tool
window closes; saved slots remain in the browser.

Automation reservations, manual actions and slots are mutually exclusive per
interface within the same page. Other interfaces remain available. This is
not a device-wide lock: other tabs, serial CLI commands, and direct requests
from trusted JavaScript can bypass it. Stopping cannot retract bytes already
queued to UART hardware.

GPIO reservations cover all D1–D8 pins; reselect a pin's mode in the GPIO
window after automation before using its controls. Separate interface locks do
not detect physical pin or PWM-slice sharing. Power control is limited to the
adjustable rail on supported boards; check target limits before enabling it.
All Power calls require recent telemetry; GPIO reads use recent telemetry, not
immediate samples. Commands do not restore previous settings on stop. A regulator
communication failure can make its state and affected settings unknown; recovery may also
fail, so check the physical output. Successful communication does not confirm
the physical power output; see the API guide for details.

## Software

Pico.Lab is built entirely on native, lightweight frameworks to maximize the RP2350's performance.

<img src="images/overview.png" width="600" alt="">

*   **Firmware Backend (C)**:
    *   Built on the **Raspberry Pi Pico SDK**.
    *   **TinyUSB** provides the serial CLI (CDC), USB Ethernet and the CMSIS-DAP probe (HID).
    *   **lwIP**: Handles TCP/IP, DHCP (assigning an IP to your PC), DNS (resolving `pico.lab`), and the embedded HTTP server.
    *   **Dual-Core Processing**: Core 0 handles networking, USB, and UI serving. Core 1 is dedicated entirely to high-frequency ADC/DMA sampling and logic capturing.
*   **Web Frontend (HTML/JS/CSS)**:
    *   The JavaScript UI bundles WinBox and CodeMirror for offline use.
    *   **WinBox.js**: Used for the robust, draggable, desktop-like window manager.
    *   **Server-Sent Events (SSE)**: Pushes high-speed live telemetry data from the Pico to the browser over TCP.

## Hardware

The default firmware targets Pico.Lab Rev 2. Standard Raspberry Pi Pico
(RP2040) and Pico 2 (RP2350) boards require a matching build. They expose
three analog inputs and have no adjustable power rail. See
[Building from Source](#building-from-source) for the board settings.

<img src="images/PCB.jpg" width="600" alt="">

The Pico.Lab board adds the following features:
* Support for logic voltages from 1.65V to 5.5V
* Adjustable power rail (0.8–5.0 V)
* 4x Analog Channels with 12V input range and op-amp buffer
* 8x Digital Inputs/Outputs with configurable pull-ups
* Current measurement for 5V, 3.3V, and adjustable rail
* Dedicated SPI, I2C and UART pins
* Protection against ESD, over-voltage, over-current, reverse current

## Current State of this Project

My main goal for this project was to be an easy-to-use toolkit for simple debugging applications. You want to know why an I2C sensor does not respond, what current your Wifi module is drawing or why a servo does not move? Just plug your hardware in and start debugging without checking a manual first. But since this is running on a 1$ microcontroller over a USB 1.1 link, don't expect the performance of professional instruments. The Pico will do significantly worse than any dedicated scope or logic analyzer. However, with the existing hardware there is still room for improvements, for example:
* [ ] Save/Restore tool configurations
* [ ] JTAG support
* [ ] a servo tester app

## Getting Started

### Flashing the firmware
1. Choose the `.uf2` built for your board and hardware revision.
2. Hold BOOTSEL while plugging in the USB cable, then copy the file to the mounted USB drive.

### Connecting to Pico.Lab
1. Connect the Pico.Lab board to your computer via USB.
2. The board will mount as a virtual network adapter. It automatically acts as a DHCP server.
3. Open your web browser and navigate to:
   * **http://pico.lab**
   * *(Alternatively, http://192.168.7.1 if your OS doesn't support local DNS).*
### Serial CLI
If you prefer a command-line interface, Pico.Lab also acts as a standard USB Serial (CDC) device. Connect via your favorite serial terminal (e.g., PuTTY) at 115200 baud.
Type `help` to see a list of commands (e.g., `gpio`, `adc`, `power`, `i2c`, `spi`, `sys`).

### SWD debug probe

Pico.Lab also works as a CMSIS-DAP (v1, HID) SWD probe. It shows up as
"PicoLab CMSIS-DAP", so tools such as probe-rs and OpenOCD can use it while the
USB network and serial interfaces keep working. JTAG, nRESET and SWO are not
supported.

**Wiring (Pico.Lab Rev 2)**

| Signal | Channel | Header pin | MCU pin |
|---|---|---|---|
| SWCLK | D7 | J6 pin 4 | GPIO8 |
| SWDIO | D8 | J6 pin 2 | GPIO7 |
| Target IO voltage | - | **J4 pin 1 (VTAR)** | - |
| GND | - | J4 pins 2, 4, 6, 8 | - |

The target-side level shifters and pull-ups are powered from **VTAR**
(1.65 V to 5.5 V), so connect it to the target's IO voltage, for example its
3.3 V. Without it no signal reaches the target. The probe does not power the
target. On a standard Pico/Pico 2, D7 and D8 are GPIO6 and GPIO7. To swap the roles, set
`DEBUG_PROBE_SWCLK_INDEX` to `7` and `DEBUG_PROBE_SWDIO_INDEX` to `6` in
[`firmware/debug_probe.h`](firmware/debug_probe.h) and rebuild. The indices are
zero-based, so 7 selects D8 and 6 selects D7.

**Usage**

Run these commands from the repository root after building. The download
command overwrites the firmware on a second Pico.Lab Rev 2 connected as the
SWD target. Check the probe and target before flashing.

```bash
probe-rs list                                   # find "PicoLab CMSIS-DAP"
probe-rs info --probe 2e8a:4035 --protocol swd --speed 1000
cd firmware
probe-rs download --probe 2e8a:4035 --chip RP235x --protocol swd --speed 2000 --verify build/pico_lab.elf
probe-rs reset --probe 2e8a:4035 --chip RP235x --protocol swd
```

The default SWD clock is 1 MHz and probe-rs' `--speed` overrides it. This was
verified on hardware by identifying an RP2350 target and flashing this firmware
to a second Pico.Lab through the first one (about 1 minute for a 2.3 MB image at
2 MHz). 103 consecutive 32 KB memory reads at 2 MHz succeeded while the web UI,
scope and logic analyzer were all running.

**Behaviour while connected**

- D7 and D8 are taken over when a debugger connects, replacing their previous
  GPIO configuration. GPIO writes and configuration for those pins are rejected
  until the debugger disconnects, which releases them as inputs (the previous
  configuration is not restored). If a debugger quits without disconnecting,
  `probe release` on the serial CLI frees them.
- The logic analyzer can still capture D7/D8, which is a convenient way to look at
  SWD traffic.
- SWD is bit-banged on core 0, which also runs USB and networking. The firmware
  caps the WAIT retry count at 100. Long transfers can delay the main loop.
  UART reception uses interrupts. Check `probe status` for receive overruns.
- Serial CLI diagnostics: `probe status` (DAP packets, longest packet time, UART
  overruns), `probe reset`, `probe release` and `sys loop` (longest stall of
  every main-loop task).

**Robustness**

A watchdog reboots the board if the main loop stalls for 3 s. A stale USB
endpoint buffer left by an abandoned control request is aborted instead of
halting the firmware (counted by `sys loop`). At start-up core 1 is reset and the
board drops off the USB bus for 300 ms, so flashing and resetting through a
debugger re-enumerates without unplugging the USB cable.

## Building from Source

### Prerequisites

* [Raspberry Pi Pico SDK](https://github.com/raspberrypi/pico-sdk) with its lwIP submodule. Set `PICO_SDK_PATH` to the SDK directory. This build uses the SDK 2.3.1 HTTP server source layout.
* CMake, Ninja or Make, Python 3, and the GNU Arm Embedded toolchain

### Build instructions

Run these commands from the root of this checkout. The default build targets
the RP2350B-based Pico.Lab Rev 2 (`PICO_BOARD=picolab`).

```bash
cmake -S firmware -B firmware/build -DPICO_BOARD=picolab
cmake --build firmware/build --parallel
```

The outputs include `firmware/build/pico_lab.uf2` for BOOTSEL and
`firmware/build/pico_lab.elf` for SWD. Use a fresh build directory when changing
boards. For a standard Pico or Pico 2, set `PICOLAB_HW_TARGET` to `HW_PICO`
in [`firmware/board_config.h`](firmware/board_config.h) and use
`-DPICO_BOARD=pico` or `-DPICO_BOARD=pico2`, respectively.

### Tests

The host-side SWD protocol and GPIO simulation tests can be run from the
repository root:

```bash
cc -std=c11 -Wall -Wextra -Wno-unused-parameter \
  -Ifirmware/tests/stubs -Ifirmware -Ifirmware/third_party/cmsis-dap \
  firmware/tests/debug_probe_test.c firmware/third_party/cmsis-dap/DAP.c \
  firmware/third_party/cmsis-dap/SW_DP.c -o /tmp/picolab-debug-probe-test
/tmp/picolab-debug-probe-test
```

Run the host tests from the repository root with Node.js and a C compiler
that supports AddressSanitizer and UndefinedBehaviorSanitizer. With
`PICOLAB_TEST_URL` unset, the hardware tests are skipped.

```bash
node --test firmware/tests/*_test.js
```

**Hardware tests switch D1, D4 and ADJ on, with ADJ up to 3.3 V.** Disconnect
all external circuits first. Keep the board connected over USB and allow agents
in the web UI.

```bash
PICOLAB_TEST_URL=http://192.168.7.1 node --test firmware/tests/agent_http_test.js firmware/tests/uart_post_test.js
```

### Clock and core voltage

The default system clock is 192 MHz. Set `-DPICOLAB_SYS_CLOCK_KHZ=<kHz>`
when configuring CMake. The firmware accepts 100000 to 266000 kHz and the
requested clock must be achievable by the PLL. Above 200 MHz the startup
voltage defaults to 1.20 V. To change it, edit `PICOLAB_VREG_MV` in
`firmware/board_config.h` (1150–1300 mV in 50 mV steps) and rebuild.
At 200 MHz and below the startup voltage is 1.10 V.

Use `sys vreg` in the serial CLI to read the core voltage. `sys vreg <mV>`
sets it until reboot in 50 mV steps, up to 1300 mV. The minimum is 1100 mV
at up to 200 MHz and 1150 mV above that. The ADC clock follows the system
clock. The scope supports up to 2 MS/s at the default clock.

**250 MHz is not recommended.** It ran through a soak test on one Rev 2 board
but was later observed to be unstable, so it is kept only as an experimental
option. Check stability and analog noise yourself before relying on any clock
above 192 MHz.

### Flashing Pico.Lab through an external SWD probe

On the Pico.Lab Rev 2 PCB, debug connector J2 uses pin 1 for GND, pin 2 for
SWDIO, and pin 3 for SWCLK. This differs from the Raspberry Pi Debug Probe
connector: use an adapter wired by signal rather than a straight-through cable.

To flash Pico.Lab Rev 2 via SWD using [probe-rs](https://probe.rs/), connect
the debug probe and run from `firmware/`:

```bash
probe-rs download --chip RP235x --protocol swd --verify build/pico_lab.elf
probe-rs reset --chip RP235x --protocol swd
```

If multiple debug probes are connected, use `probe-rs list` to identify the
desired probe and add `--probe VID:PID:SERIAL` to both commands.

## Disclosure about AI Usage

While I remain pessimistic about the impact of AI on humanity, there is no putting it back in the box. For this project, I tried to embrace it and used it heavily to generate the firmware, web frontend and parts of the documentation. I wanted to see what I could achieve in the same amount of time that I normally put into my hobby projects. All art, design and architecture were conceived by me. 

## License

This project is licensed under the **GPL-3.0 License** - see the [LICENSE](LICENSE) file for details.
Copyright © 2026 Maximilian Kern.
