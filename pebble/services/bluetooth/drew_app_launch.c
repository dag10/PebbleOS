/* SPDX-FileCopyrightText: 2026 Drew Gottlieb */
/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>

#include <pbl/bluetooth/clients/gatt.h>
#include <pbl/logging/logging.h>
#include <pbl/pp/session.h>

#include <kernel/event_loop.h>
#include <pebble/services/bluetooth/drew_app_launch.h>

PBL_LOG_MODULE_DECLARE(service_bluetooth, CONFIG_SERVICE_BLUETOOTH_LOG_LEVEL);

//! A 32-bit UUID expanded with the Pebble base UUID, XXXXXXXX-328E-0FBB-C642-1AA6699BDADA.
#define APP_LAUNCH_UUID128_INIT(u)                                                         \
  BLE_UUID128_INIT(0xDA, 0xDA, 0x9B, 0x69, 0xA6, 0x1A, 0x42, 0xC6, 0xBB, 0x0F, 0x8E, 0x32, \
                   (u) & 0xff, ((u) >> 8) & 0xff, ((u) >> 16) & 0xff, ((u) >> 24) & 0xff)

static const ble_uuid128_t s_svc_uuid = APP_LAUNCH_UUID128_INIT(0x20000000);
static const ble_uuid128_t s_chr_uuid = APP_LAUNCH_UUID128_INIT(0x20000001);

enum {
  CHR_APP_LAUNCH,
  CHR_NUM,
};

static const ble_uuid_t *const s_chr_uuids[CHR_NUM] = {
  [CHR_APP_LAUNCH] = &s_chr_uuid.u,
};

PBL_BT_GATTC_SERVICE_DEFINE(s_service, &s_svc_uuid.u, s_chr_uuids, 0, 0);

static void prv_trigger(void) {
  const int rc = pbl_bt_gattc_service_read(&s_service, CHR_APP_LAUNCH);
  // -ENOTCONN: the phone is gone, or does not have the service.
  if (rc != 0 && rc != -ENOTCONN) {
    PBL_LOG_ERR("App relaunch failed: %d", rc);
  }
}

// On the host task.
static void prv_discovered(struct pbl_bt_gattc_service *svc, int status) {
  PBL_LOG_DBG("App launch service: status=%d", status);
  // If there is no system session, try launching the phone app
  if (status == 0 && !pbl_pp_session_get_system()) {
    prv_trigger();
  }
}

// On the host task. The read is only there to make iOS wake or relaunch the phone app; its value
// is unused.
static void prv_read(struct pbl_bt_gattc_service *svc, uint8_t chr, int status, const uint8_t *data,
                     uint16_t len) {
  PBL_LOG_DBG("App launch read done: status=%d", status);
}

static const struct pbl_bt_gattc_service_cb s_service_cb = {
  .discovered = prv_discovered,
  .read = prv_read,
};

void drew_app_launch_start(uint16_t conn_handle) {
  const int rc = pbl_bt_gattc_service_start(&s_service, conn_handle, &s_service_cb);
  if (rc != 0) {
    PBL_LOG_ERR("Could not look for the app launch service (%d)", rc);
  }
}

void drew_app_launch_handle_services_changed(void) {
  const int rc = pbl_bt_gattc_service_rediscover(&s_service);
  if (rc != 0) {
    PBL_LOG_ERR("Could not look for the app launch service again (%d)", rc);
  }
}

void drew_app_launch_stop(void) {
  pbl_bt_gattc_service_stop(&s_service);
}

static void prv_session_closed_kernel_main_cb(void *data) {
  prv_trigger();
}

static void prv_session_cb(struct pbl_pp_session *session, enum pbl_pp_session_event event,
                           void *user_data) {
  // The transport may hold its locks here. When the phone disconnected, the service is forgotten
  // by the time the callback runs, and nothing is read.
  if (event == PBL_PP_SESSION_CLOSED) {
    launcher_task_add_callback(prv_session_closed_kernel_main_cb, nullptr);
  }
}

PBL_PP_SESSION_LISTENER_DEFINE(drew_app_launch, prv_session_cb, nullptr);
