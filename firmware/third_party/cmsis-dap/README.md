CMSIS-DAP sources from Raspberry Pi debugprobe revision
`262f9625d75a2bad8d76cc228ee5e21ca3a64d3a`, originally provided by Arm
under Apache-2.0. `DAP.c` is modified to advertise one packet and no atomic
commands, and to cap the WAIT retry count with `DAP_MAX_TRANSFER_RETRY`, the
value match retry count with `DAP_MAX_MATCH_RETRY`, and the pin wait time with
`DAP_MAX_SWJ_PINS_WAIT_US`, because commands run in the watchdog-supervised main
loop.
See LICENSE and the individual source headers.
