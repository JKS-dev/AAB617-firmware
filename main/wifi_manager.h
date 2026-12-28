#pragma once

#include <stdbool.h>
#include "freertos/FreeRTOS.h"

/* Starts Wi-Fi and the setup button. Returns once connected or in setup mode. */
void wifi_manager_start(void);

/* Waits until the station has an IP address. Returns false on timeout. */
bool wifi_manager_wait_connected(TickType_t timeout);
