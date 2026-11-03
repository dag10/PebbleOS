/* SPDX-FileCopyrightText: 2024 Google LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include <pbl/fs/fs.h>
#include <pbl/settings/settings.h>
#include <pbl/util/size.h>
#include <pbl/util/uuid.h>

#include <apps/system/quick_launch_watchface.h>
#include <clar.h>
#include <pebble/services/activity/activity.h>
#include <pebble/services/blob_db/prefs_db.h>
#include <shell/normal/quick_launch.h>
#include <shell/prefs.h>
#include <shell/prefs_private.h>

// Fixture
////////////////////////////////////////////////////////////////

// Fakes
////////////////////////////////////////////////////////////////
#include <fake_kernel_services_notifications.h>
#include <fake_pfs.h>
#include <fake_spi_flash.h>
#include <fake_sys_work.h>

// Stubs
////////////////////////////////////////////////////////////////
#include <stubs_dark_mode_updater.h>

void prefs_sync_init(void) {
}

void event_put(PebbleEvent *event) {
}

void language_pack_enable(bool enable) {
}

void test_prefs_db__initialize(void) {
  fake_spi_flash_init(0, 0x1000000);
  fake_pfs_mount();
}

void test_prefs_db__cleanup(void) {
}

void test_prefs_db__get_length(void) {
  Uuid uuid = {0, 1, 2, 3};
  const char *key = "workerId";
  int key_len = strlen(key);
  cl_assert_equal_i(prefs_db_insert((uint8_t *)key, key_len, (uint8_t *)&uuid, sizeof(uuid)), 0);
  cl_assert_equal_i(prefs_db_get_len((uint8_t *)key, key_len), sizeof(uuid));
}

void test_prefs_db__insert_and_read(void) {
  uint32_t set_value = 42;

  // NOTE: We intentionally put one garbage character after the key to catch errors
  // that assume the key is 0 terminated
  const char *key = "lightTimeoutMsX";
  int key_len = strlen(key) - 1;

  // Set initial value
  backlight_set_timeout_ms(set_value + 1);

  // Insert and check the length
  cl_assert_equal_i(
      prefs_db_insert((uint8_t *)key, key_len, (uint8_t *)&set_value, sizeof(set_value)), 0);
  cl_assert_equal_i(prefs_db_get_len((uint8_t *)key, key_len), sizeof(set_value));

  // Read it back
  uint32_t get_value;
  cl_assert_equal_i(
      prefs_db_read((uint8_t *)key, key_len, (uint8_t *)&get_value, sizeof(get_value)), 0);
  cl_assert_equal_i(set_value, get_value);

  // If we get the pref setting now, it should still be the old value because we haven't
  // issued the blob_db update event yet
  uint32_t get_pref = backlight_get_timeout_ms();
  cl_assert_equal_i(get_pref, set_value + 1);

  // Issue the blob_db update event
  PebbleBlobDBEvent event = (PebbleBlobDBEvent){
    .db_id = BlobDBIdPrefs,
    .type = BlobDBEventTypeInsert,
    .key = (uint8_t *)key,
    .key_len = key_len,
  };
  prefs_private_handle_blob_db_event(&event);
  get_pref = backlight_get_timeout_ms();
  cl_assert(get_pref == get_value);

  // Set new value using the set call and read it back using prefs_db
  uint32_t new_set_value = 4242;
  backlight_set_timeout_ms(new_set_value);
  cl_assert_equal_i(
      prefs_db_read((uint8_t *)key, key_len, (uint8_t *)&get_value, sizeof(get_value)), 0);
  cl_assert_equal_i(new_set_value, get_value);

  // Try and insert an unknown key. It should fail
  const char *bad_key = "bad_key";
  int bad_key_len = strlen(bad_key);
  cl_assert(prefs_db_insert((uint8_t *)bad_key, bad_key_len, (uint8_t *)&set_value,
                            sizeof(set_value)) < 0);
  cl_assert(prefs_db_get_len((uint8_t *)bad_key, bad_key_len) < 0);
  cl_assert(
      prefs_db_read((uint8_t *)bad_key, bad_key_len, (uint8_t *)&get_value, sizeof(get_value)) < 0);

  // Try and insert the wrong size for a known key, it should fail
  cl_assert(prefs_db_insert((uint8_t *)key, key_len, (uint8_t *)&set_value, sizeof(set_value) + 1) <
            0);
  // Read it back
  cl_assert(prefs_db_read((uint8_t *)key, key_len, (uint8_t *)&get_value, sizeof(get_value) + 1) <
            0);
}

static void prv_insert_from_phone(const char *key, const void *value, size_t value_len) {
  const int key_len = strlen(key);
  cl_assert_equal_i(prefs_db_insert((uint8_t *)key, key_len, (uint8_t *)value, value_len), 0);
  PebbleBlobDBEvent event = (PebbleBlobDBEvent){
    .db_id = BlobDBIdPrefs,
    .type = BlobDBEventTypeInsert,
    .key = (uint8_t *)key,
    .key_len = key_len,
  };
  prefs_private_handle_blob_db_event(&event);
}

void test_prefs_db__dark_mode(void) {
  shell_prefs_set_dark_mode(DarkModeScheduled);
  cl_assert_equal_i(shell_prefs_get_dark_mode(), DarkModeScheduled);

  const uint8_t on = DarkModeOn;
  prv_insert_from_phone("darkMode", &on, sizeof(on));
  cl_assert_equal_i(shell_prefs_get_dark_mode(), DarkModeOn);

  // An out of range mode falls back to Off, also in the backing store
  const uint8_t invalid = DarkModeCount;
  prv_insert_from_phone("darkMode", &invalid, sizeof(invalid));
  cl_assert_equal_i(shell_prefs_get_dark_mode(), DarkModeOff);
  uint8_t stored;
  cl_assert_equal_i(prefs_db_read((uint8_t *)"darkMode", strlen("darkMode"), &stored, 1), 0);
  cl_assert_equal_i(stored, DarkModeOff);
}

void test_prefs_db__dark_mode_schedule(void) {
  const DarkModeSchedule schedule = {
    .from_hour = 22,
    .from_minute = 30,
    .to_hour = 6,
    .to_minute = 15,
  };
  shell_prefs_set_dark_mode_schedule(&schedule);
  DarkModeSchedule read;
  shell_prefs_get_dark_mode_schedule(&read);
  cl_assert_equal_m(&read, &schedule, sizeof(schedule));

  // Any out of range field resets the whole schedule to the default
  const DarkModeSchedule invalid[] = {
    {.from_hour = 24},
    {.from_minute = 60},
    {.to_hour = 24},
    {.to_minute = 60},
  };
  const DarkModeSchedule expected = {.from_hour = 19, .from_minute = 0, .to_hour = 7};
  for (size_t i = 0; i < PBL_ARRAY_SIZE(invalid); i++) {
    shell_prefs_set_dark_mode_schedule(&schedule);
    prv_insert_from_phone("darkModeSchedule", &invalid[i], sizeof(invalid[i]));
    shell_prefs_get_dark_mode_schedule(&read);
    cl_assert_equal_m(&read, &expected, sizeof(expected));
  }
}

void test_prefs_db__backlight_preset_from_phone(void) {
  backlight_set_preset(BacklightPreset_Advanced);
  backlight_set_intensity(10);
  backlight_set_timeout_ms(3000);

  const uint8_t max = BacklightPreset_MaxBrightness;
  prv_insert_from_phone("lightPreset", &max, sizeof(max));
  fake_sys_work_callbacks_invoke_pending();
  cl_assert_equal_i(backlight_get_intensity(), 100);
  cl_assert_equal_i(backlight_get_timeout_ms(), 5000);
  cl_assert_equal_i(backlight_get_preset(), BacklightPreset_MaxBrightness);

  // Advanced leaves the underlying settings alone
  backlight_set_intensity(10);
  const uint8_t advanced = BacklightPreset_Advanced;
  prv_insert_from_phone("lightPreset", &advanced, sizeof(advanced));
  fake_sys_work_callbacks_invoke_pending();
  cl_assert_equal_i(backlight_get_intensity(), 10);
  cl_assert_equal_i(backlight_get_preset(), BacklightPreset_Advanced);
}

void test_prefs_db__insights_style_from_phone(void) {
  cl_assert_equal_i(activity_prefs_get_insights_style(), ActivityInsightsStyle_Standard);

  const uint8_t playful = ActivityInsightsStyle_Playful;
  prv_insert_from_phone("activityInsightsStyle", &playful, sizeof(playful));
  cl_assert_equal_i(activity_prefs_get_insights_style(), ActivityInsightsStyle_Playful);

  // A style from a newer phone app reads as the standard one
  const uint8_t unknown = ActivityInsightsStyleCount + 1;
  prv_insert_from_phone("activityInsightsStyle", &unknown, sizeof(unknown));
  cl_assert_equal_i(activity_prefs_get_insights_style(), ActivityInsightsStyle_Standard);
}

void test_prefs_db__activity_summary_minute_from_phone(void) {
  cl_assert_equal_i(activity_prefs_get_activity_summary_minute(), ACTIVITY_DEFAULT_SUMMARY_MINUTE);

  const uint16_t valid_minutes[] = {
    (22 * PBL_MIN_PER_HOUR) + 30,
    0,
    PBL_MIN_PER_DAY - 1,
  };
  for (size_t i = 0; i < PBL_ARRAY_SIZE(valid_minutes); i++) {
    prv_insert_from_phone("activitySummaryMinute", &valid_minutes[i], sizeof(valid_minutes[i]));
    cl_assert_equal_i(activity_prefs_get_activity_summary_minute(), valid_minutes[i]);
  }

  // Out-of-range values fall back to the default, also in the backing store
  const uint16_t invalid_minutes[] = {
    PBL_MIN_PER_DAY,
    UINT16_MAX,
  };
  for (size_t i = 0; i < PBL_ARRAY_SIZE(invalid_minutes); i++) {
    const uint16_t custom = 21 * PBL_MIN_PER_HOUR;
    prv_insert_from_phone("activitySummaryMinute", &custom, sizeof(custom));
    prv_insert_from_phone("activitySummaryMinute", &invalid_minutes[i], sizeof(invalid_minutes[i]));
    cl_assert_equal_i(activity_prefs_get_activity_summary_minute(),
                      ACTIVITY_DEFAULT_SUMMARY_MINUTE);

    uint16_t stored = 0;
    cl_assert_equal_i(
        prefs_db_read((uint8_t *)"activitySummaryMinute", strlen("activitySummaryMinute"),
                      (uint8_t *)&stored, sizeof(stored)),
        0);
    cl_assert_equal_i(stored, ACTIVITY_DEFAULT_SUMMARY_MINUTE);
  }

  // Direct setter updates the pref and ignores out-of-range values
  activity_prefs_set_activity_summary_minute(23 * PBL_MIN_PER_HOUR);
  cl_assert_equal_i(activity_prefs_get_activity_summary_minute(), 23 * PBL_MIN_PER_HOUR);
  activity_prefs_set_activity_summary_minute(PBL_MIN_PER_DAY);
  cl_assert_equal_i(activity_prefs_get_activity_summary_minute(), 23 * PBL_MIN_PER_HOUR);

  // Wrong value length is rejected
  const uint8_t wrong_len = 0;
  cl_assert(prefs_db_insert((uint8_t *)"activitySummaryMinute", strlen("activitySummaryMinute"),
                            &wrong_len, sizeof(wrong_len)) < 0);
}

// Mirrors QuickLaunchPreference in shell/normal/prefs.c, the record behind "qlSingleClick*".
typedef struct {
  bool enabled;
  Uuid uuid;
} TestQuickLaunchPreference;

static void prv_insert_tap_pref(const char *key, bool enabled, const Uuid *uuid) {
  const TestQuickLaunchPreference pref = {
    .enabled = enabled,
    .uuid = *uuid,
  };
  prv_insert_from_phone(key, &pref, sizeof(pref));
}

void test_prefs_db__quick_launch_tap_sent_to_watchface(void) {
  const Uuid watchface_uuid = QUICK_LAUNCH_WATCHFACE_UUID;
  const Uuid other_uuid = {0, 1, 2, 3};

  // The defaults (Health / Timeline) keep both taps for the system.
  cl_assert(!quick_launch_single_click_is_sent_to_watchface(BUTTON_ID_UP));
  cl_assert(!quick_launch_single_click_is_sent_to_watchface(BUTTON_ID_DOWN));

  // Up and Down are independent.
  prv_insert_tap_pref("qlSingleClickUp", true, &watchface_uuid);
  cl_assert(quick_launch_single_click_is_sent_to_watchface(BUTTON_ID_UP));
  cl_assert(!quick_launch_single_click_is_sent_to_watchface(BUTTON_ID_DOWN));

  prv_insert_tap_pref("qlSingleClickDown", true, &watchface_uuid);
  cl_assert(quick_launch_single_click_is_sent_to_watchface(BUTTON_ID_DOWN));

  // A disabled binding, or one to anything else, keeps the tap for the system.
  prv_insert_tap_pref("qlSingleClickUp", false, &watchface_uuid);
  cl_assert(!quick_launch_single_click_is_sent_to_watchface(BUTTON_ID_UP));
  prv_insert_tap_pref("qlSingleClickDown", true, &other_uuid);
  cl_assert(!quick_launch_single_click_is_sent_to_watchface(BUTTON_ID_DOWN));

  // Select has no tap binding, and Back's is unassigned by default.
  cl_assert(!quick_launch_single_click_is_sent_to_watchface(BUTTON_ID_SELECT));
  cl_assert(!quick_launch_single_click_is_sent_to_watchface(BUTTON_ID_BACK));
}

void test_prefs_db__quick_launch_tap_back_sent_to_watchface(void) {
  const Uuid watchface_uuid = QUICK_LAUNCH_WATCHFACE_UUID;

  // Unassigned by default, which keeps Back's stock tap.
  cl_assert(!quick_launch_single_click_is_enabled(BUTTON_ID_BACK));
  cl_assert(!quick_launch_single_click_is_sent_to_watchface(BUTTON_ID_BACK));

  prv_insert_tap_pref("qlSingleClickBack", true, &watchface_uuid);
  cl_assert(quick_launch_single_click_is_enabled(BUTTON_ID_BACK));
  cl_assert(quick_launch_single_click_is_sent_to_watchface(BUTTON_ID_BACK));
  cl_assert(!quick_launch_single_click_is_sent_to_watchface(BUTTON_ID_SELECT));

  // The prefs outlive the test.
  const Uuid invalid_uuid = UUID_INVALID_INIT;
  prv_insert_tap_pref("qlSingleClickBack", false, &invalid_uuid);
}

void test_prefs_db__quick_launch_hold_sent_to_watchface(void) {
  const Uuid watchface_uuid = QUICK_LAUNCH_WATCHFACE_UUID;

  // The defaults (unassigned, Back toggles Quiet Time) keep every hold for the system.
  for (ButtonId button = 0; button < NUM_BUTTONS; button++) {
    cl_assert(!quick_launch_is_sent_to_watchface(button));
  }

  prv_insert_tap_pref("qlSelect", true, &watchface_uuid);
  prv_insert_tap_pref("qlBack", true, &watchface_uuid);
  cl_assert(quick_launch_is_sent_to_watchface(BUTTON_ID_SELECT));
  cl_assert(quick_launch_is_sent_to_watchface(BUTTON_ID_BACK));
  cl_assert(!quick_launch_is_sent_to_watchface(BUTTON_ID_UP));
  // A hold binding is independent of the tap binding of the same button.
  cl_assert(!quick_launch_single_click_is_sent_to_watchface(BUTTON_ID_BACK));

  // The prefs outlive the test.
  const Uuid invalid_uuid = UUID_INVALID_INIT;
  prv_insert_tap_pref("qlSelect", false, &invalid_uuid);
  prv_insert_tap_pref("qlBack", false, &invalid_uuid);
}

void test_prefs_db__quick_launch_combo_tap(void) {
  const Uuid other_uuid = {0, 1, 2, 3};
  const Uuid invalid_uuid = UUID_INVALID_INIT;

  cl_assert(!quick_launch_combo_tap_is_enabled(BUTTON_ID_UP, 1));
  cl_assert(!quick_launch_combo_tap_is_enabled(BUTTON_ID_DOWN, 1));
  cl_assert(!quick_launch_combo_tap_is_enabled(BUTTON_ID_UP, 2));
  cl_assert(!quick_launch_combo_tap_is_enabled(BUTTON_ID_DOWN, 2));

  // Tap Back+Up/Down read the prefs of the Squeeze gestures they replaced.
  prv_insert_tap_pref("qlSqueezeBackDown", true, &other_uuid);
  cl_assert(!quick_launch_combo_tap_is_enabled(BUTTON_ID_UP, 1));
  cl_assert(quick_launch_combo_tap_is_enabled(BUTTON_ID_DOWN, 1));
  cl_assert(!quick_launch_combo_tap_is_enabled(BUTTON_ID_DOWN, 2));

  prv_insert_tap_pref("qlSqueezeBackUp", true, &other_uuid);
  cl_assert(quick_launch_combo_tap_is_enabled(BUTTON_ID_UP, 1));
  cl_assert(!quick_launch_combo_tap_is_enabled(BUTTON_ID_UP, 2));

  // The double taps have their own prefs.
  prv_insert_tap_pref("qlDoubleTapBackUp", true, &other_uuid);
  cl_assert(quick_launch_combo_tap_is_enabled(BUTTON_ID_UP, 2));
  cl_assert(!quick_launch_combo_tap_is_enabled(BUTTON_ID_DOWN, 2));
  prv_insert_tap_pref("qlDoubleTapBackDown", true, &other_uuid);
  cl_assert(quick_launch_combo_tap_is_enabled(BUTTON_ID_DOWN, 2));

  // An invalid UUID is never enabled.
  prv_insert_tap_pref("qlSqueezeBackDown", true, &invalid_uuid);
  cl_assert(!quick_launch_combo_tap_is_enabled(BUTTON_ID_DOWN, 1));
  cl_assert(quick_launch_combo_tap_is_enabled(BUTTON_ID_DOWN, 2));
  prv_insert_tap_pref("qlDoubleTapBackDown", true, &invalid_uuid);
  cl_assert(!quick_launch_combo_tap_is_enabled(BUTTON_ID_DOWN, 2));

  // Back+Select has its own pair of prefs.
  cl_assert(!quick_launch_combo_tap_is_enabled(BUTTON_ID_SELECT, 1));
  cl_assert(!quick_launch_combo_tap_is_enabled(BUTTON_ID_SELECT, 2));
  prv_insert_tap_pref("qlTapBackSelect", true, &other_uuid);
  cl_assert(quick_launch_combo_tap_is_enabled(BUTTON_ID_SELECT, 1));
  cl_assert(!quick_launch_combo_tap_is_enabled(BUTTON_ID_SELECT, 2));
  prv_insert_tap_pref("qlDoubleTapBackSelect", true, &other_uuid);
  cl_assert(quick_launch_combo_tap_is_enabled(BUTTON_ID_SELECT, 2));
  prv_insert_tap_pref("qlTapBackSelect", true, &invalid_uuid);
  cl_assert(!quick_launch_combo_tap_is_enabled(BUTTON_ID_SELECT, 1));
  cl_assert(quick_launch_combo_tap_is_enabled(BUTTON_ID_SELECT, 2));

  // The triple taps have their own prefs too.
  cl_assert(!quick_launch_combo_tap_is_enabled(BUTTON_ID_UP, 3));
  cl_assert(!quick_launch_combo_tap_is_enabled(BUTTON_ID_DOWN, 3));
  cl_assert(!quick_launch_combo_tap_is_enabled(BUTTON_ID_SELECT, 3));
  prv_insert_tap_pref("qlTripleTapBackUp", true, &other_uuid);
  cl_assert(quick_launch_combo_tap_is_enabled(BUTTON_ID_UP, 3));
  cl_assert(!quick_launch_combo_tap_is_enabled(BUTTON_ID_DOWN, 3));
  prv_insert_tap_pref("qlTripleTapBackDown", true, &other_uuid);
  cl_assert(quick_launch_combo_tap_is_enabled(BUTTON_ID_DOWN, 3));
  cl_assert(!quick_launch_combo_tap_is_enabled(BUTTON_ID_SELECT, 3));
  prv_insert_tap_pref("qlTripleTapBackSelect", true, &other_uuid);
  cl_assert(quick_launch_combo_tap_is_enabled(BUTTON_ID_SELECT, 3));
  prv_insert_tap_pref("qlTripleTapBackSelect", true, &invalid_uuid);
  cl_assert(!quick_launch_combo_tap_is_enabled(BUTTON_ID_SELECT, 3));
  cl_assert(quick_launch_combo_tap_is_enabled(BUTTON_ID_SELECT, 2));

  // The prefs outlive the test.
  prv_insert_tap_pref("qlSqueezeBackUp", false, &invalid_uuid);
  prv_insert_tap_pref("qlDoubleTapBackUp", false, &invalid_uuid);
  prv_insert_tap_pref("qlDoubleTapBackSelect", false, &invalid_uuid);
  prv_insert_tap_pref("qlTripleTapBackUp", false, &invalid_uuid);
  prv_insert_tap_pref("qlTripleTapBackDown", false, &invalid_uuid);
}

extern void shell_prefs_init(void);

static int prv_shell_pref_len(const char *key) {
  struct pbl_settings_file file;
  cl_assert_equal_i(pbl_settings_open(&file, SHELL_PREFS_FILE_NAME, SHELL_PREFS_FILE_LEN), 0);
  const int len = pbl_settings_get_len(&file, key, strlen(key) + 1);
  pbl_settings_close(&file);
  return len;
}

void test_prefs_db__launcher_sort_mode_moves_to_its_drew_key(void) {
  pbl_fs_format("/");
  shell_prefs_set_launcher_sort_mode(LauncherSortMode_Default);
  pbl_fs_format("/");

  // The mode as the watch stored it under its old key.
  struct pbl_settings_file file;
  cl_assert_equal_i(pbl_settings_open(&file, SHELL_PREFS_FILE_NAME, SHELL_PREFS_FILE_LEN), 0);
  const LauncherSortMode mode = LauncherSortMode_RecentlyUsed;
  cl_assert_equal_i(
      pbl_settings_set(&file, "launcherSortMode", sizeof("launcherSortMode"), &mode, sizeof(mode)),
      0);
  pbl_settings_close(&file);

  shell_prefs_init();
  cl_assert_equal_i(shell_prefs_get_launcher_sort_mode(), LauncherSortMode_RecentlyUsed);
  cl_assert(prv_shell_pref_len("launcherSortMode") <= 0);
  cl_assert_equal_i(prv_shell_pref_len("drewLauncherSortMode"), sizeof(mode));

  // Once moved, the new key wins and the old one isn't read again.
  shell_prefs_set_launcher_sort_mode(LauncherSortMode_Default);
  shell_prefs_init();
  cl_assert_equal_i(shell_prefs_get_launcher_sort_mode(), LauncherSortMode_Default);
}
