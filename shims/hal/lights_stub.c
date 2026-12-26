/*
 * Copyright (C) 2026 BackDroid Contributors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * BackDroid bare-metal lights HAL (lights.default.so).
 * Drives LCD backlight and RGB notification/battery/attention LEDs via sysfs
 * when writable; succeeds cleanly as a no-op if a node is absent.
 */

#define LOG_TAG "lights_backdroid"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <cutils/log.h>
#include <hardware/hardware.h>
#include <hardware/lights.h>

#define LCD_BACKLIGHT_PATH "/sys/class/leds/lcd-backlight/brightness"
#define RED_LED_PATH       "/sys/class/leds/red/brightness"
#define GREEN_LED_PATH     "/sys/class/leds/green/brightness"
#define BLUE_LED_PATH      "/sys/class/leds/blue/brightness"

static void write_int(const char *path, int value)
{
    int fd = open(path, O_WRONLY);
    if (fd < 0) return;

    char buf[16];
    int len = snprintf(buf, sizeof(buf), "%d\n", value);
    if (len > 0) {
        ssize_t ignored = write(fd, buf, (size_t)len);
        (void)ignored;
    }
    close(fd);
}

static int rgb_to_brightness(struct light_state_t const *state)
{
    int color = (int)state->color;
    return ((77 * ((color >> 16) & 0xff)) +
            (150 * ((color >> 8) & 0xff)) +
            (29 * (color & 0xff))) >> 8;
}

static int set_light_backlight(struct light_device_t *dev,
                               struct light_state_t const *state)
{
    (void)dev;
    if (!state) return 0;
    write_int(LCD_BACKLIGHT_PATH, rgb_to_brightness(state));
    return 0;
}

static int set_light_rgb(struct light_device_t *dev,
                         struct light_state_t const *state)
{
    (void)dev;
    if (!state) return 0;

    unsigned int color = state->color;
    int red = (int)((color >> 16) & 0xffu);
    int green = (int)((color >> 8) & 0xffu);
    int blue = (int)(color & 0xffu);

    write_int(RED_LED_PATH, red);
    write_int(GREEN_LED_PATH, green);
    write_int(BLUE_LED_PATH, blue);
    return 0;
}

static int set_light_noop(struct light_device_t *dev,
                          struct light_state_t const *state)
{
    (void)dev; (void)state;
    return 0;
}

static int lights_close(struct hw_device_t *dev)
{
    free(dev);
    return 0;
}

static int lights_open(const struct hw_module_t *module,
                       const char *name,
                       struct hw_device_t **device)
{
    if (!name || !device) return -EINVAL;

    int (*set_light)(struct light_device_t *, struct light_state_t const *) = set_light_noop;
    if (strcmp(name, LIGHT_ID_BACKLIGHT) == 0) {
        set_light = set_light_backlight;
    } else if (strcmp(name, LIGHT_ID_BATTERY) == 0 ||
               strcmp(name, LIGHT_ID_NOTIFICATIONS) == 0 ||
               strcmp(name, LIGHT_ID_ATTENTION) == 0) {
        set_light = set_light_rgb;
    } else if (strcmp(name, LIGHT_ID_KEYBOARD) != 0 &&
               strcmp(name, LIGHT_ID_BUTTONS) != 0 &&
               strcmp(name, LIGHT_ID_BLUETOOTH) != 0 &&
               strcmp(name, LIGHT_ID_WIFI) != 0) {
        return -EINVAL;
    }

    struct light_device_t *dev = (struct light_device_t *)calloc(1, sizeof(*dev));
    if (!dev) return -ENOMEM;

    dev->common.tag = HARDWARE_DEVICE_TAG;
    dev->common.version = 0;
    dev->common.module = (struct hw_module_t *)module;
    dev->common.close = lights_close;
    dev->set_light = set_light;

    *device = &dev->common;
    return 0;
}

static struct hw_module_methods_t lights_module_methods = {
    .open = lights_open,
};

struct hw_module_t HAL_MODULE_INFO_SYM = {
    .tag = HARDWARE_MODULE_TAG,
    .module_api_version = 1,
    .hal_api_version = 0,
    .id = LIGHTS_HARDWARE_MODULE_ID,
    .name = "BackDroid Bare-Metal Lights HAL",
    .author = "BackDroid Contributors",
    .methods = &lights_module_methods,
};
