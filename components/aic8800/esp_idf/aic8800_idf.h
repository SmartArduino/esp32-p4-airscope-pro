// SPDX-License-Identifier: Apache-2.0
// Shared by the ESP-IDF side of the AIC8800 port. Not a public header.
#pragma once

#include "esp_err.h"
#include <stdbool.h>

// Enumerates the (already powered) chip on SDMMC slot 1 and identifies it.
esp_err_t aic8800_bus_probe(void);

// Makes the next probe use the slow clock.
void aic8800_bus_slow_down(void);

// The driver reported an error while it was starting.
bool aic8800_failed(void);

// Called by the driver task before it stops the driver and cuts the power.
void aic8800_going_down(void);

// Firmware log filter: 2 = errors, 3 = warnings, 4 = info, 5 = verbose.
void aic8800_log_level(int severity);
