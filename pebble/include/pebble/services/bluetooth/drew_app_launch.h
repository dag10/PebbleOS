/* SPDX-FileCopyrightText: 2026 Drew Gottlieb */
/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stdint.h>

/**
 * @defgroup services_bluetooth_drew_app_launch DrewPebbleOS app launch client
 * @{
 *
 * DrewMobileApp publishes the App Launch service on iOS. Reading its characteristic makes iOS
 * wake, or relaunch, the app. It is read when the service is found while there is no Pebble
 * protocol session, and whenever a session closes. Phones without the service are left alone.
 *
 * These are for KernelMain.
 */

/** @brief Look for the service on the connection of the phone. */
void drew_app_launch_start(uint16_t conn_handle);

/** @brief The services of the phone changed: look for the service again. */
void drew_app_launch_handle_services_changed(void);

/** @brief The phone disconnected: forget the service. */
void drew_app_launch_stop(void);

/** @} */
