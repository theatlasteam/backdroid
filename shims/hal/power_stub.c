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
 * BackDroid bare-metal power HAL stub (power.default.so).
 */

#define LOG_TAG "power_backdroid"

#include <hardware/hardware.h>
#include <hardware/power.h>

static void power_init(struct power_module *module)
{
    (void)module;
}

static void power_set_interactive(struct power_module *module, int on)
{
    (void)module; (void)on;
}

static void power_hint(struct power_module *module, power_hint_t hint, void *data)
{
    (void)module; (void)hint; (void)data;
}

static struct hw_module_methods_t power_module_methods = {
    .open = NULL,
};

struct power_module HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = POWER_MODULE_API_VERSION_0_2,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = POWER_HARDWARE_MODULE_ID,
        .name = "BackDroid Bare-Metal Power HAL",
        .author = "BackDroid Contributors",
        .methods = &power_module_methods,
    },
    .init = power_init,
    .setInteractive = power_set_interactive,
    .powerHint = power_hint,
};
