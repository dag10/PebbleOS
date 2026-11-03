/* SPDX-FileCopyrightText: 2026 Drew Gottlieb */
/* SPDX-License-Identifier: Apache-2.0 */

#include <inttypes.h>
#include <string.h>

#include <pbl/bluetooth/bond.h>
#include <pbl/kernel/malloc.h>
#include <pbl/kernel/mutex.h>
#include <pbl/kernel/work.h>
#include <pbl/logging/logging.h>
#include <pbl/pp/endpoint.h>
#include <pbl/pp/send.h>
#include <pbl/pp/session.h>
#include <pbl/settings/settings.h>
#include <pbl/util/math.h>

#include <applib/event_service_client.h>
#include <kernel/events.h>
#include <pebble/services/drew_protocol.h>
#include <pebble/services/drew_updates.h>
#include <system/version.h>

PBL_LOG_MODULE_DEFINE(service_drew_protocol, CONFIG_SERVICE_DREW_PROTOCOL_LOG_LEVEL);

//! @file
//! The Drew endpoint (docs/drew-os-extensions.md in pebble-workspace). Multi-byte integers are
//! little-endian. The phone's features are cached in the "drewproto" settings file, tied to the
//! bond of the phone that sent them, so the Ping Phone row outlives a dropped session.

#define HELLO_FLAG_REPLY_REQUESTED (1 << 0)
//! The bitmap the watch sends: 64 bits.
#define HELLO_FEATURES_LENGTH     (8)
#define HELLO_MAX_FEATURES_LENGTH (32)
#define HELLO_MAX_BUILD_LENGTH    (63)

#define HELLO_RETRY_MS  (5000)
#define HELLO_MAX_SENDS (3)

#define HEARTBEAT_PERIOD_MINS (5)

#define CACHE_FILE       "/drewproto"
#define CACHE_FILE_SIZE  (512)
#define CACHE_KEY        "phone"
#define CACHE_KEY_LENGTH (5)
//! Version 1 named the phone by its bonding id.
#define CACHE_VERSION (2)
//! Version, whether there is a phone, its address (type and value), its features.
#define CACHE_RECORD_BYTES    (17)
#define CACHE_ADDRESS_OFFSET  (2)
#define CACHE_FEATURES_OFFSET (9)

typedef struct Outbound {
  size_t length;
  uint8_t data[];
} Outbound;

//! The phone the watch is bonded with, by its identity address.
typedef struct Phone {
  //! False without a bond, as in QEMU.
  bool bonded;
  ble_addr_t address;
} Phone;

typedef struct PhoneCache {
  Phone phone;
  uint64_t features;
} PhoneCache;

static PBL_MUTEX_DEFINE(s_mutex);
//! Guarded by s_mutex.
static PhoneCache s_cache;

//! Handshake state, touched only on KernelBG.
static struct pbl_delayed_work s_hello_timer;
static bool s_awaiting_phone_hello;
static uint8_t s_hello_sends;

static uint32_t s_heartbeat_cookie;

// Features
////////////

uint64_t drew_protocol_local_features(void) {
  uint64_t features = 0;
#ifdef CONFIG_SERVICE_DREW_UPDATES
  features |= DREW_FEATURE_BIT(DrewFeatureUpdates);
#endif
  features |= DREW_FEATURE_BIT(DrewFeatureHeartbeat);
  features |= DREW_FEATURE_BIT(DrewFeatureFindPhone);
#ifndef CONFIG_RECOVERY_FW
  features |= DREW_FEATURE_BIT(DrewFeatureNotificationFlags);
#endif
  features |= DREW_FEATURE_BIT(DrewFeaturePrefs);
  return features;
}

static void prv_first_bond_cb(const struct pbl_bt_bond_info *info, void *user_data) {
  Phone *phone = user_data;
  if (!phone->bonded) {
    *phone = (Phone){
      .bonded = true,
      .address = info->addr,
    };
  }
}

//! The phone the cache is for. Only one bond is kept.
static Phone prv_active_phone(void) {
  Phone phone = {};
  pbl_bt_foreach_bond(prv_first_bond_cb, &phone);
  return phone;
}

static bool prv_is_same_phone(const Phone *a, const Phone *b) {
  return (a->bonded == b->bonded) && (!a->bonded || ble_addr_cmp(&a->address, &b->address) == 0);
}

uint64_t drew_protocol_phone_features(void) {
  const Phone active = prv_active_phone();
  pbl_mutex_lock(&s_mutex, PBL_FOREVER);
  const uint64_t features = prv_is_same_phone(&s_cache.phone, &active) ? s_cache.features : 0;
  pbl_mutex_unlock(&s_mutex);
  return features;
}

bool drew_protocol_has_feature(DrewFeature feature) {
  const uint64_t bit = DREW_FEATURE_BIT(feature);
  return (drew_protocol_local_features() & bit) && (drew_protocol_phone_features() & bit);
}

// Cache
/////////

static void prv_put_le64(uint8_t *out, uint64_t value) {
  for (int i = 0; i < 8; i++) {
    out[i] = (uint8_t)(value >> (8 * i));
  }
}

static uint64_t prv_get_le64(const uint8_t *in, size_t length) {
  uint64_t value = 0;
  for (size_t i = 0; i < length && i < 8; i++) {
    value |= (uint64_t)in[i] << (8 * i);
  }
  return value;
}

static void prv_load_cache(void) {
  PhoneCache cache = {};
  struct pbl_settings_file file;
  if (pbl_settings_open(&file, CACHE_FILE, CACHE_FILE_SIZE) == 0) {
    uint8_t record[CACHE_RECORD_BYTES];
    if (pbl_settings_get_len(&file, CACHE_KEY, CACHE_KEY_LENGTH) == CACHE_RECORD_BYTES &&
        pbl_settings_get(&file, CACHE_KEY, CACHE_KEY_LENGTH, record, sizeof(record)) == 0 &&
        record[0] == CACHE_VERSION) {
      cache = (PhoneCache){
        .phone.bonded = record[1],
        .phone.address.type = record[CACHE_ADDRESS_OFFSET],
        .features = prv_get_le64(&record[CACHE_FEATURES_OFFSET], 8),
      };
      memcpy(cache.phone.address.val, &record[CACHE_ADDRESS_OFFSET + 1],
             sizeof(cache.phone.address.val));
    }
    pbl_settings_close(&file);
  }
  pbl_mutex_lock(&s_mutex, PBL_FOREVER);
  s_cache = cache;
  pbl_mutex_unlock(&s_mutex);
}

//! Stores @p features for @p phone; true if that changed what the active phone has.
static bool prv_store_cache(Phone phone, uint64_t features) {
  const uint64_t old_features = drew_protocol_phone_features();
  pbl_mutex_lock(&s_mutex, PBL_FOREVER);
  const bool changed = !prv_is_same_phone(&s_cache.phone, &phone) || (s_cache.features != features);
  s_cache = (PhoneCache){
    .phone = phone,
    .features = features,
  };
  pbl_mutex_unlock(&s_mutex);
  if (!changed) {
    return false;
  }

  uint8_t record[CACHE_RECORD_BYTES] = {CACHE_VERSION, phone.bonded, phone.address.type};
  memcpy(&record[CACHE_ADDRESS_OFFSET + 1], phone.address.val, sizeof(phone.address.val));
  prv_put_le64(&record[CACHE_FEATURES_OFFSET], features);
  struct pbl_settings_file file;
  if (pbl_settings_open(&file, CACHE_FILE, CACHE_FILE_SIZE) == 0) {
    pbl_settings_set(&file, CACHE_KEY, CACHE_KEY_LENGTH, record, sizeof(record));
    pbl_settings_close(&file);
  }
  return drew_protocol_phone_features() != old_features;
}

static void prv_post_features_event(void) {
  PebbleEvent e = {
    .type = PEBBLE_DREW_EVENT,
    .drew.type = DrewEventPhoneFeatures,
  };
  event_put(&e);
}

//! Forgets the cached phone features when their phone's bond is deleted. On the system work queue.
static void prv_bond_deleted(const ble_addr_t *address) {
  // The phone paired again since.
  if (pbl_bt_bond_get(address, nullptr) == 0) {
    return;
  }
  const Phone deleted = {
    .bonded = true,
    .address = *address,
  };
  pbl_mutex_lock(&s_mutex, PBL_FOREVER);
  const bool cached = prv_is_same_phone(&s_cache.phone, &deleted) && s_cache.features;
  pbl_mutex_unlock(&s_mutex);
  if (cached) {
    prv_store_cache((Phone){}, 0);
    prv_post_features_event();
  }
}

PBL_BT_BOND_LISTENER_DEFINE(drew_protocol, .deleted = prv_bond_deleted);

// Outbound
////////////

static void prv_send_cb(void *data) {
  Outbound *message = data;
  struct pbl_pp_session *session = pbl_pp_session_get_system();
  if (session) {
    pbl_pp_send(session, DREW_PROTOCOL_ENDPOINT_ID, message->data, message->length,
                PBL_PP_DEFAULT_TIMEOUT_MS);
  }
  pbl_free(message);
}

bool drew_protocol_send(DrewService service, uint8_t command, const uint8_t *payload,
                        size_t length) {
  const size_t total = DREW_PROTOCOL_HEADER_LENGTH + length;
  if (total > DREW_PROTOCOL_MAX_SEND_LENGTH || !pbl_pp_session_get_system()) {
    return false;
  }
  Outbound *message = pbl_malloc(sizeof(Outbound) + total);
  if (!message) {
    return false;
  }
  message->length = total;
  memcpy(message->data, DREW_PROTOCOL_MAGIC, DREW_PROTOCOL_MAGIC_LENGTH);
  message->data[4] = DREW_PROTOCOL_FRAME_VERSION;
  message->data[5] = service;
  message->data[6] = command;
  if (length) {
    memcpy(&message->data[DREW_PROTOCOL_HEADER_LENGTH], payload, length);
  }
  if (!pbl_sys_work_call(prv_send_cb, message)) {
    pbl_free(message);
    return false;
  }
  return true;
}

static void prv_send_hello(uint8_t flags) {
  const char *build = TINTIN_METADATA.version_tag;
  const size_t build_length =
      strnlen(build, PBL_MIN(sizeof(TINTIN_METADATA.version_tag), (size_t)HELLO_MAX_BUILD_LENGTH));
  uint8_t payload[3 + HELLO_FEATURES_LENGTH + HELLO_MAX_BUILD_LENGTH];
  size_t n = 0;
  payload[n++] = flags;
  payload[n++] = HELLO_FEATURES_LENGTH;
  prv_put_le64(&payload[n], drew_protocol_local_features());
  n += HELLO_FEATURES_LENGTH;
  payload[n++] = build_length;
  memcpy(&payload[n], build, build_length);
  n += build_length;
  drew_protocol_send(DrewServiceCore, DrewCoreCommandWatchHello, payload, n);
}

// Heartbeat
/////////////

static void prv_put_le32(uint8_t *out, uint32_t value) {
  for (int i = 0; i < 4; i++) {
    out[i] = (uint8_t)(value >> (8 * i));
  }
}

static uint32_t prv_get_le32(const uint8_t *in) {
  return (uint32_t)in[0] | ((uint32_t)in[1] << 8) | ((uint32_t)in[2] << 16) |
         ((uint32_t)in[3] << 24);
}

//! Wakes a phone app that asked for it (a suspended iOS app, for one) every few minutes.
static void prv_send_heartbeat_kernel_bg_cb(void *unused) {
  if (!drew_protocol_has_feature(DrewFeatureHeartbeat)) {
    return;
  }
  uint8_t payload[4];
  prv_put_le32(payload, ++s_heartbeat_cookie);
  const bool sent =
      drew_protocol_send(DrewServiceCore, DrewCoreCommandHeartbeat, payload, sizeof(payload));
  PBL_LOG_DBG("Heartbeat %" PRIu32 ", sent=%d", s_heartbeat_cookie, (int)sent);
}

static void prv_heartbeat_timer_cb(struct pbl_work *work) {
  pbl_sys_work_call(prv_send_heartbeat_kernel_bg_cb, nullptr);
}

static struct pbl_wallclock_work s_heartbeat_timer;

// Handshake
/////////////

static void prv_hello_timer_cb(struct pbl_work *work);

static void prv_send_hello_and_wait(void) {
  s_hello_sends++;
  prv_send_hello(HELLO_FLAG_REPLY_REQUESTED);
  pbl_delayed_work_reschedule(&pbl_sys_workq_high, &s_hello_timer, PBL_MSEC(HELLO_RETRY_MS));
}

static void prv_hello_timeout_kernel_bg_cb(void *unused) {
  if (!s_awaiting_phone_hello || !pbl_pp_session_get_system()) {
    return;
  }
  if (s_hello_sends < HELLO_MAX_SENDS) {
    prv_send_hello_and_wait();
    return;
  }
  // Not DrewMobileApp: nothing on this phone has Drew features.
  PBL_LOG_DBG("No PhoneHello after %u hellos", s_hello_sends);
  s_awaiting_phone_hello = false;
  if (prv_store_cache(prv_active_phone(), 0)) {
    prv_post_features_event();
  }
}

static void prv_hello_timer_cb(struct pbl_work *work) {
  pbl_sys_work_call(prv_hello_timeout_kernel_bg_cb, nullptr);
}

static void prv_session_opened_kernel_bg_cb(void *unused) {
  if (!pbl_pp_session_get_system()) {
    return;
  }
  s_awaiting_phone_hello = true;
  s_hello_sends = 0;
  prv_send_hello_and_wait();
}

static void prv_session_closed_kernel_bg_cb(void *unused) {
  s_awaiting_phone_hello = false;
  pbl_delayed_work_cancel(&s_hello_timer);
}

static void prv_comm_session_event_handler(PebbleEvent *e, void *context) {
  const PebbleCommSessionEvent *event = &e->bluetooth.comm_session_event;
  if (!event->is_system) {
    return;
  }
  pbl_sys_work_call(
      event->is_open ? prv_session_opened_kernel_bg_cb : prv_session_closed_kernel_bg_cb, nullptr);
}

// Inbound
///////////

static void prv_handle_phone_hello(const uint8_t *payload, size_t length) {
  // flags, features_len, features, build_len, build
  if (length < 2) {
    PBL_LOG_WRN("Short PhoneHello");
    return;
  }
  const uint8_t flags = payload[0];
  const size_t features_length = payload[1];
  if (features_length > HELLO_MAX_FEATURES_LENGTH || length < 3 + features_length) {
    PBL_LOG_WRN("Bad PhoneHello features");
    return;
  }
  const uint8_t *features_bytes = &payload[2];
  const size_t build_length = payload[2 + features_length];
  if (length < 3 + features_length + build_length) {
    PBL_LOG_WRN("Bad PhoneHello build");
    return;
  }
  char build[HELLO_MAX_BUILD_LENGTH + 1];
  const size_t build_copy = PBL_MIN(build_length, (size_t)HELLO_MAX_BUILD_LENGTH);
  memcpy(build, &payload[3 + features_length], build_copy);
  build[build_copy] = '\0';

  // Bits 64 and up aren't used yet.
  const uint64_t features = prv_get_le64(features_bytes, features_length);
  PBL_LOG_DBG("PhoneHello from %s: features 0x%08" PRIx32 "%08" PRIx32 ", flags 0x%x", build,
              (uint32_t)(features >> 32), (uint32_t)features, flags);
  const uint64_t unknown = features & ~drew_protocol_local_features();
  if (unknown) {
    PBL_LOG_DBG("Phone features this firmware lacks: 0x%08" PRIx32 "%08" PRIx32,
                (uint32_t)(unknown >> 32), (uint32_t)unknown);
  }

  s_awaiting_phone_hello = false;
  pbl_delayed_work_cancel(&s_hello_timer);
  prv_store_cache(prv_active_phone(), features);
  // Posted on every hello, so a page waiting on the phone can stop waiting.
  prv_post_features_event();
  if (flags & HELLO_FLAG_REPLY_REQUESTED) {
    prv_send_hello(0 /* flags */);
  }
}

static void prv_handle_core(uint8_t command, const uint8_t *payload, size_t length) {
  switch (command) {
    case DrewCoreCommandPhoneHello:
      prv_handle_phone_hello(payload, length);
      return;
    case DrewCoreCommandHeartbeatAck:
      if (length < 4) {
        PBL_LOG_WRN("Short HeartbeatAck");
        return;
      }
      PBL_LOG_DBG("HeartbeatAck %" PRIu32, prv_get_le32(payload));
      return;
    default:
      PBL_LOG_WRN("Unknown Core command 0x%x", command);
      return;
  }
}

void drew_protocol_msg_callback(struct pbl_pp_session *session, const uint8_t *data,
                                size_t length) {
  if (length < DREW_PROTOCOL_HEADER_LENGTH ||
      memcmp(data, DREW_PROTOCOL_MAGIC, DREW_PROTOCOL_MAGIC_LENGTH) != 0) {
    PBL_LOG_WRN("0xde01 message without the DREW magic, dropped (an endpoint collision?)");
    return;
  }
  const uint8_t version = data[4];
  const uint8_t service = data[5];
  const uint8_t command = data[6];
  if (version != DREW_PROTOCOL_FRAME_VERSION) {
    PBL_LOG_WRN("Unknown frame version %u, dropped", version);
    return;
  }
  if (!(command & DREW_PROTOCOL_COMMAND_FROM_PHONE)) {
    PBL_LOG_WRN("Watch-to-phone command 0x%x of service 0x%x from the phone, dropped", command,
                service);
    return;
  }
  const uint8_t *payload = &data[DREW_PROTOCOL_HEADER_LENGTH];
  const size_t payload_length = length - DREW_PROTOCOL_HEADER_LENGTH;
  switch (service) {
    case DrewServiceCore:
      prv_handle_core(command, payload, payload_length);
      return;
#ifdef CONFIG_SERVICE_DREW_UPDATES
    case DrewServiceUpdates:
      drew_updates_handle_message(command, payload, payload_length);
      return;
#endif
    default:
      PBL_LOG_WRN("Unknown service 0x%x, dropped", service);
      return;
  }
}

PBL_PP_ENDPOINT_DEFINE(DREW_PROTOCOL_ENDPOINT_ID, drew_protocol_msg_callback);

// Init
////////

void drew_protocol_init(void) {
  pbl_delayed_work_init(&s_hello_timer, prv_hello_timer_cb);
  prv_load_cache();
  pbl_wallclock_work_init(&s_heartbeat_timer, prv_heartbeat_timer_cb);
  pbl_wallclock_work_start(&pbl_sys_workq_high, &s_heartbeat_timer, 60, HEARTBEAT_PERIOD_MINS);

  static EventServiceInfo s_session_event_info;
  s_session_event_info = (EventServiceInfo){
    .type = PEBBLE_COMM_SESSION_EVENT,
    .handler = prv_comm_session_event_handler,
  };
  event_service_client_subscribe(&s_session_event_info);

  // The session may have opened before this subscribed.
  if (pbl_pp_session_get_system()) {
    pbl_sys_work_call(prv_session_opened_kernel_bg_cb, nullptr);
  }
}
