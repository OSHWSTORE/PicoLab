#ifndef PICOLAB_DEBUG_PROBE_H
#define PICOLAB_DEBUG_PROBE_H

#include <stdbool.h>
#include <stdint.h>

#ifndef DEBUG_PROBE_SWCLK_INDEX
#define DEBUG_PROBE_SWCLK_INDEX 6
#endif
#ifndef DEBUG_PROBE_SWDIO_INDEX
#define DEBUG_PROBE_SWDIO_INDEX 7
#endif

typedef struct {
    bool connected;
    uint32_t packets;
    uint32_t last_us;
    uint32_t max_us;
} debug_probe_stats_t;

void debug_probe_init(void);
void debug_probe_get_stats(debug_probe_stats_t *stats);
void debug_probe_reset_stats(void);
void debug_probe_task(void);
void debug_probe_disconnect(void);
bool debug_probe_pin_owned(int pin_index);
void debug_probe_port_on(void);
void debug_probe_port_off(void);
void debug_probe_swdio_direction(bool output);

#endif
