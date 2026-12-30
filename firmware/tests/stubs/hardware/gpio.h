#ifndef TEST_HARDWARE_GPIO_H
#define TEST_HARDWARE_GPIO_H
#include <stdbool.h>
#include <stdint.h>
void gpio_set_dir(unsigned pin, bool output);
void gpio_put(unsigned pin, bool value);
void gpio_init(unsigned pin);
bool gpio_get(unsigned pin);
#endif
