/* SPDX-License-Identifier: MIT
 * Card lighting through the board's own LED controller on the GPU's I2C bus
 * (the bus the stock driver registers; Linux i2c-dev inside LKL). Boards are
 * recognised by PCI ids from a table, each entry naming its controller
 * protocol; nothing is written to a board that is not in the table, and the
 * controllers' "save to flash" registers are never touched (changes last
 * until the card loses power). The state found at start is put back on the
 * normal release. */
#ifndef READY_GPU_LED_H
#define READY_GPU_LED_H
#include <stdbool.h>
#include <stddef.h>

enum { READY_GPU_LED_NVIDIA = 1, READY_GPU_LED_AMD = 2 };
enum { READY_LED_DEFAULT = 0, READY_LED_OFF, READY_LED_STATIC, READY_LED_BREATHING, READY_LED_CYCLE };

typedef struct {
    int mode;            /* READY_LED_*; DEFAULT leaves the board as it was */
    unsigned color;      /* 0xRRGGBB */
    int brightness;      /* 0..100 */
    int speed;           /* 0 slow, 1 medium, 2 fast */
} ready_gpu_led_request;

void ready_gpu_led_request_defaults(ready_gpu_led_request *r);
/* "led.mode", "led.color", "led.brightness", "led.speed"; false for other keys. */
bool ready_gpu_led_parse(ready_gpu_led_request *r, const char *key, const char *value);

/* Finds the board's controller; capability lines ("led=...") into OUT. */
void ready_gpu_led_start(int vendor);
void ready_gpu_led_probe(char *out, size_t size);
/* Applies R (DEFAULT: restores what was found at start). DETAIL gets a short
 * outcome, empty when nothing was done. */
bool ready_gpu_led_apply(const ready_gpu_led_request *r, bool force, char *detail, size_t size);
void ready_gpu_led_stop(void);

/* From ready_linux_gpu.c. */
long ready_linux_i2c_open(unsigned bus);
long ready_linux_open_readonly(const char *path);
long ready_linux_open(const char *path); /* read-write, inside LKL */
long ready_linux_ioctl(long fd, unsigned long request, void *argument);
long ready_linux_pread(long fd, void *data, size_t size, long long offset);
void ready_linux_close(long fd);

#endif
