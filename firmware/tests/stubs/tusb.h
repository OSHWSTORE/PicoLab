#ifndef TEST_TUSB_H
#define TEST_TUSB_H
#include <stdbool.h>
#include <stdint.h>
typedef enum { HID_REPORT_TYPE_OUTPUT = 2 } hid_report_type_t;
bool tud_hid_ready(void);
bool tud_hid_report(uint8_t report_id, const void *data, uint16_t length);
#endif
