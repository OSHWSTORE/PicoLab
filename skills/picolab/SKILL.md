---
name: picolab
description: Working methods for the Pico.Lab USB bench tool (adjustable supply, digital pins, analog inputs, I2C, SPI, UART) through its MCP server or /api/v1. Use it to bring up a new or unknown board safely, identify an I2C or SPI device, find a UART's settings, or find out why a circuit does not work.
---

# Working with Pico.Lab

The tools describe their own arguments and limits, and errors say what to do
next. This file only covers how to combine them. If the `picolab` MCP server is
not connected, use `http://192.168.7.1/api/v1` (`GET` it for a description).

## Rules

- Call `get_state` first. It may show outputs or supplies that the user set.
- You cannot see the wiring. Ask the user what is connected to which pin, and
  which supply voltage the part needs. Never guess a voltage.
- On a Pico.Lab board D1 to D8, I2C, SPI and UART use the voltage wired to VTAR
  (1.65 to 5.5 V). It must be the logic voltage of the connected part. Ask what
  VTAR is wired to: without it no signal passes, and if it is wired to ADJ, the
  signals change and go off with ADJ. A plain Pico always uses 3.3 V.
- Because of the level shifters the board sees its own side of an output, not
  the connector. To prove an output works, wire it to an analog input and use
  `measure`.
- Change one thing at a time and measure after it.
- Report what you measured, not what you set. Say what you could not check.
- Finish with `make_safe`, unless the user wants the outputs kept on. Outputs
  you leave on go off by themselves after `auto_off_minutes` without a call.
- `stopped_by_user` means the user pressed Stop. Do not look for another way;
  tell them what you were doing.

## Bring up a new board

1. Ask for the supply voltage and the current it should draw.
2. With ADJ off, `measure` ADJ_V. If it is not near 0 V, something else feeds
   the board; ask before going on.
3. `set_power` with that voltage and a low current limit, such as 50 to 100 mA.
4. `measure` ADJ_V and ADJ_MA for one second. If the voltage is clearly below
   the setting, the limit is probably active: switch off, look for a short or
   a reversed part, and do not simply raise the limit.
5. If both are plausible, raise the limit to what the board needs.
6. Then measure the board's own supply rails with A1 to A4, and after that try
   the buses. The Pico.Lab board reads up to about 11 V; a plain Pico, which has
   no ADJ, only takes 3.3 V. `get_state` names the board.

## Identify an unknown I2C device

1. `i2c` with `scan`. If the lines are stuck low, check power and wiring first.
2. If nothing answers: is VTAR wired, is the part powered, are SDA and SCL
   swapped, is the ground shared? Try 100 kHz or slower.
   A Pico.Lab board has 10 kOhm pull-ups to VTAR built in.
3. An address only narrows it down, because many parts share one. Common ones:
   0x3C displays, 0x48 ADCs and temperature sensors, 0x50 to 0x57 EEPROMs,
   0x68 motion sensors and clocks, 0x76 and 0x77 pressure sensors.
4. Confirm with an ID register and `write_read`, for example register `D0` for
   Bosch pressure sensors or `75` for InvenSense motion sensors.
5. Only read until the part is known. A write to a wrong part can change its
   stored settings.

## Identify an SPI flash chip

Send `9F` and read 3 bytes: manufacturer, type, size. All `FF` or all `00`
means that nothing answers: check VTAR, chip select, power and swapped data
lines.

## Find the settings of a UART

1. Ask which pin is TX, and connect it to RX. Both sides need the same ground.
2. Read with `uart` at 115200, then 9600, 57600, 38400, 19200 and 230400, while
   the device sends something, such as its start messages.
3. Readable text means the right speed. Random bytes mean a wrong speed; no
   bytes mean wiring, VTAR, power or a silent device.
4. Then send `\r\n` and look for a prompt.

## Find out why something does not work

Go from the supply to the signal: ADJ_V and ADJ_MA, then VTAR, then the idle
level of each line, then whether it changes during use. A wire from VTAR or a
signal to an analog input shows its real voltage.
`measure` misses signals above about 10 kHz on D pins; ask the user to use the
logic analyzer or oscilloscope on the web page for those.
