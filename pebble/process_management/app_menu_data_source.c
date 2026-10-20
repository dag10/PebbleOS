/* SPDX-FileCopyrightText: 2024 Google LLC */
/* SPDX-License-Identifier: Apache-2.0 */

#include "app_menu_data_source.h"

#include <inttypes.h>
#include <string.h>

#include <pbl/kernel/assert.h>
#include <pbl/kernel/malloc.h>
#include <pbl/logging/logging.h>
#include <pbl/util/math.h>
#include <pbl/util/size.h>
#include <pbl/util/testing.h>

#include <applib/app_malloc.h>
#include <applib/ui/menu_layer.h>
#include <apps/system_app_ids.h>
#include <pebble/services/process_management/app_order_storage.h>
#include <process_management/app_manager.h>
#include <resource/resource_ids.auto.h>
#include <syscall/syscall.h>

static void add_app_with_install_id(const AppInstallEntry *entry, AppMenuDataSource *source);
static bool remove_app_with_install_id(const AppInstallId install_id, AppMenuDataSource *source);
static AppMenuNode *prv_find_node_with_install_id(const AppInstallId install_id,
                                                  const AppMenuDataSource *const source);
static void prv_unload_node(const AppMenuDataSource *source, AppMenuNode *node);
static void prv_update_recommended(AppMenuDataSource *source);

////////////////////////////////
// List helper functions
////////////////////////////////

static bool prv_is_app_filtered_out(AppInstallEntry *entry, AppMenuDataSource *const source) {
  return (source->callbacks.filter && (source->callbacks.filter(source, entry) == false));
}

/////////////////////////
// Order List helpers
/////////////////////////

//! Place these in the order that is desired in the Launcher.
//! Set `move_on_activity` to true if you only want the item to jump to the top during communication
//! The movement will not happen while looking at the launcher, it will only refresh on a
//! close->open
static const struct {
  AppInstallId install_id;
  bool move_on_activity;
} s_override_table[] = {
  {APP_ID_SPORTS, false},
  {APP_ID_GOLF, false},
#ifdef APP_ID_WORKOUT
  {APP_ID_WORKOUT, true},
#endif
  {APP_ID_MUSIC, true},
};

// Returns 0 if not in table. Otherwise, returns the rank in `s_override_table`. Rank is
// where the lowest index returns the highest rank
static int prv_override_index(AppInstallId app_id) {
  const uint32_t num_overrides = PBL_ARRAY_SIZE(s_override_table);
  for (uint32_t i = 0; i < num_overrides; i++) {
    AppInstallId cur_id = s_override_table[i].install_id;
    if (cur_id == app_id) {
      const bool should_move =
          (!s_override_table[i].move_on_activity || app_install_is_prioritized(cur_id));
      return (should_move) ? (num_overrides - i + 1) : 0;
    }
  }
  return 0;
}

static int prv_app_override_comparator(AppInstallId app_id, AppInstallId new_id) {
  return (prv_override_index(app_id) - prv_override_index(new_id));
}

static int prv_comparator_ascending_zero_last(unsigned int a, unsigned int b) {
  return ((a != 0) && (b != 0)) ? (b - a) : // Sort in ascending order
             (a - b);                       // 0 should be sorted last so invert the sort
}

PBL_T_STATIC int prv_app_node_comparator(void *app_node_ref, void *new_node_ref) {
  const AppMenuNode *app_node = app_node_ref;
  const AppMenuNode *new_node = new_node_ref;

  const bool is_app_quick_launch = (app_node->visibility == ProcessVisibilityQuickLaunch);
  const bool is_new_quick_launch = (new_node->visibility == ProcessVisibilityQuickLaunch);
  const int override_cmp_rv =
      prv_app_override_comparator(app_node->install_id, new_node->install_id);
  if (is_app_quick_launch != is_new_quick_launch) {
    // Quick Launch only apps are first
    return (is_app_quick_launch ? 1 : 0) - (is_new_quick_launch ? 1 : 0);
  } else if (override_cmp_rv) {
    // Apps that override storage, record, and install order
    return (override_cmp_rv);
  } else if (app_node->storage_order != new_node->storage_order) {
    // Storage order (smallest first)
    return prv_comparator_ascending_zero_last(app_node->storage_order, new_node->storage_order);
  } else if (app_node->record_order != new_node->record_order) {
    // Record order (smallest first)
    return prv_comparator_ascending_zero_last(app_node->record_order, new_node->record_order);
  } else {
    // AppInstallId (smallest first)
    return new_node->install_id - app_node->install_id;
  }
}

//! Compares names ignoring ASCII case
static int prv_name_compare(const char *a, const char *b) {
  for (;; a++, b++) {
    const int ca = ((*a >= 'A') && (*a <= 'Z')) ? (*a - 'A' + 'a') : (unsigned char)*a;
    const int cb = ((*b >= 'A') && (*b <= 'Z')) ? (*b - 'A' + 'a') : (unsigned char)*b;
    if ((ca != cb) || (ca == '\0')) {
      return ca - cb;
    }
  }
}

PBL_T_STATIC int prv_recently_used_comparator(void *app_node_ref, void *new_node_ref) {
  const AppMenuNode *app_node = app_node_ref;
  const AppMenuNode *new_node = new_node_ref;
  if (app_node->last_used != new_node->last_used) {
    // Most recent first; never used (0) sorts last
    return (new_node->last_used > app_node->last_used) ? -1 : 1;
  }
  return prv_app_node_comparator(app_node_ref, new_node_ref);
}

PBL_T_STATIC int prv_alphabetical_comparator(void *app_node_ref, void *new_node_ref) {
  const AppMenuNode *app_node = app_node_ref;
  const AppMenuNode *new_node = new_node_ref;
  const int name_cmp_rv = prv_name_compare(new_node->name, app_node->name);
  if (name_cmp_rv) {
    return name_cmp_rv;
  }
  return prv_app_node_comparator(app_node_ref, new_node_ref);
}

static Comparator prv_get_comparator(const AppMenuDataSource *source) {
  switch (source->sort_mode) {
    case AppMenuSortMode_RecentlyUsed:
      return prv_recently_used_comparator;
    case AppMenuSortMode_Alphabetical:
      return prv_alphabetical_comparator;
    case AppMenuSortMode_Default:
    case AppMenuSortModeCount:
      break;
  }
  return prv_app_node_comparator;
}

static void prv_set_storage_order(AppMenuDataSource *source, AppMenuNode *menu_node,
                                  AppMenuOrderStorage *storage, bool update_and_take_ownership) {
  if (!storage) {
    return;
  }

  for (int i = 0; i < storage->list_length; i++) {
    const AppInstallId storage_app_id = storage->id_list[i];
    if (storage_app_id == INSTALL_ID_INVALID) {
      continue;
    }

    const AppMenuStorageOrder new_storage_order =
        (AppMenuStorageOrder)i + AppMenuStorageOrderGeneralOrderOffset;

    if (menu_node && (menu_node->install_id == storage_app_id)) {
      menu_node->storage_order = new_storage_order;
      if (!update_and_take_ownership) {
        break;
      } else {
        continue;
      }
    }

    if (update_and_take_ownership) {
      AppMenuNode *other_node = prv_find_node_with_install_id(storage_app_id, source);
      if (other_node) {
        other_node->storage_order = new_storage_order;
      }
    }
  }
  if (update_and_take_ownership) {
    app_free(storage);
  }
}

static void prv_sorted_add(AppMenuDataSource *source, AppMenuNode *menu_node) {
  // Update the entire list order only if we've just read the order in this context. If we haven't
  // just read the order, then we're building a list starting from an empty list, so just set the
  // order for the new node.
  prv_set_storage_order(source, menu_node, source->order_storage ?: app_order_read_order(),
                        (source->order_storage == nullptr));

  // If we're adding the Settings app node to the list and it hasn't received a storage order,
  // then give it its default order
  if ((menu_node->install_id == APP_ID_SETTINGS) &&
      (menu_node->storage_order == AppMenuStorageOrder_NoOrder)) {
    menu_node->storage_order = AppMenuStorageOrder_SettingsDefaultOrder;
  }

  if (source->sort_mode == AppMenuSortMode_RecentlyUsed) {
    // As with the order above, read the usage only if we're not building the whole list
    AppUsageList *usage = source->usage ?: app_usage_storage_read();
    menu_node->last_used = app_usage_list_get_last_used(usage, &menu_node->uuid);
    if (!source->usage) {
      app_free(usage);
    }
  }

  source->list = (AppMenuNode *)list_sorted_add(&source->list->node, &menu_node->node,
                                                prv_get_comparator(source), true /* ascending */);
}

////////////////////////////////
// AppInstallManager Callbacks
////////////////////////////////

typedef struct InstallData {
  AppInstallId id;
  AppMenuDataSource *source;
  InstallEventType event_type;
} InstallData;

void prv_alert_data_source_changed(AppMenuDataSource *data_source) {
  if (data_source->callbacks.changed) {
    data_source->callbacks.changed(data_source->callback_context);
  }
}

static void prv_do_app_added(AppMenuDataSource *source, AppInstallId install_id);
static void prv_do_app_removed(AppMenuDataSource *source, AppInstallId install_id);
static void prv_do_app_icon_name_updated(AppMenuDataSource *source, AppInstallId install_id);
static void prv_do_app_db_cleared(AppMenuDataSource *source);

void prv_handle_app_event(void *data) {
  InstallData *install_data = data;
  AppMenuDataSource *source = install_data->source;
  AppInstallId install_id = install_data->id;

  // Before the handlers below alert the client: the change may add or remove a recommended app
  prv_update_recommended(source);

  switch (install_data->event_type) {
    case APP_AVAILABLE:
      prv_do_app_added(source, install_id);
      break;
    case APP_REMOVED:
      prv_do_app_removed(source, install_id);
      break;
    case APP_ICON_NAME_UPDATED:
      prv_do_app_icon_name_updated(source, install_id);
      break;
    case APP_DB_CLEARED:
      prv_do_app_db_cleared(source);
      break;
    default:
      break;
  }

  pbl_free(install_data);
}

void prv_send_callback_to_app(AppMenuDataSource *data_source, AppInstallId install_id,
                              InstallEventType event_type) {
  InstallData *install_data = pbl_malloc_check(sizeof(InstallData));
  *install_data = (InstallData){
    .id = install_id,
    .source = data_source,
    .event_type = event_type,
  };
  process_manager_send_callback_event_to_process(PebbleTask_App, prv_handle_app_event,
                                                 install_data);
}

//! Must be run from the app task
static void prv_do_app_added(AppMenuDataSource *source, AppInstallId install_id) {
  AppInstallEntry entry;
  if (!app_install_get_entry_for_install_id(install_id, &entry) ||
      prv_is_app_filtered_out(&entry, source)) {
    return;
  }

  add_app_with_install_id(&entry, source);
  prv_alert_data_source_changed(source);
}

//! Called when an application is installed
static void prv_app_added_callback(const AppInstallId install_id, void *data) {
  AppMenuDataSource *data_source = data;
  prv_send_callback_to_app(data_source, install_id, APP_AVAILABLE);
}

//! Must be run from the app task
static void prv_do_app_removed(AppMenuDataSource *source, AppInstallId install_id) {
  // Don't filter, just always try removing from the list:
  const bool is_removed = remove_app_with_install_id(install_id, source);
  if (is_removed) {
    prv_alert_data_source_changed(source);
  }
}

//! Called when an application is uninstalled
static void prv_app_removed_callback(const AppInstallId install_id, void *data) {
  AppMenuDataSource *data_source = data;
  prv_send_callback_to_app(data_source, install_id, APP_REMOVED);
}

//! Must be run from the app task
static void prv_do_app_icon_name_updated(AppMenuDataSource *source, AppInstallId install_id) {
  AppInstallEntry entry;
  if (!app_install_get_entry_for_install_id(install_id, &entry)) {
    return;
  }

  AppMenuNode *node = prv_find_node_with_install_id(install_id, source);
  if (prv_is_app_filtered_out(&entry, source)) {
    if (node == nullptr) {
      // Changed and still excluded:
      return;
    }
    // Changed and is now excluded:
    prv_unload_node(source, node);
  } else {
    // Changed and is now included:
    if (node == nullptr) {
      add_app_with_install_id(&entry, source);
    }
  }
  prv_alert_data_source_changed(source);
}

static void prv_app_icon_name_updated_callback(const AppInstallId install_id, void *data) {
  AppMenuDataSource *data_source = data;
  prv_send_callback_to_app(data_source, install_id, APP_ICON_NAME_UPDATED);
}

//! Must be run from the app task
static void prv_do_app_db_cleared(AppMenuDataSource *source) {
  AppMenuNode *iter = source->list;
  while (iter) {
    AppMenuNode *temp = (AppMenuNode *)list_get_next((ListNode *)iter);

    // if the node belonged to the app_db, remove
    if (app_install_id_from_app_db(iter->install_id)) {
      prv_unload_node(source, iter);
    }
    iter = temp;
  }

  prv_alert_data_source_changed(source);
}

static void prv_app_db_cleared_callback(const AppInstallId install_id, void *data) {
  // data is just a pointer to the AppMenuDataSource
  prv_send_callback_to_app((AppMenuDataSource *)data, INSTALL_ID_INVALID, APP_DB_CLEARED);
}

static bool prv_app_enumerate_callback(AppInstallEntry *entry, void *data) {
  if (prv_is_app_filtered_out(entry, (AppMenuDataSource *)data)) {
    return true; // continue
  }
  add_app_with_install_id(entry, data);
  return true; // continue
}

////////////////////
// Add / remove helper functions:

// Menu icons are at most 25x25 (clipped to 32x32 when drawn), well within this
#define APP_MENU_ICON_MAX_SIZE (8 * 1024)

// This function should only be called once per app entry. The icon from the app will either be
// loaded and cached or we will load the default system icon that is set by the client.
static void prv_load_list_item_icon(AppMenuDataSource *source, AppMenuNode *node) {
  // Should only call this function if the icon has not been loaded
  PBL_ASSERTN(node->icon == nullptr);

  if (node->icon_resource_id != RESOURCE_ID_INVALID) {
    // Skip icons too large for the app heap: the allocation would croak, not fail
    const size_t icon_size = sys_resource_size(node->app_num, node->icon_resource_id);
    if ((node->app_num != SYSTEM_APP) && (icon_size > APP_MENU_ICON_MAX_SIZE)) {
      PBL_LOG_WRN("Icon of app %" PRId32 " is too large (%zu bytes), using the default",
                  node->install_id, icon_size);
    } else {
      node->icon = gbitmap_create_with_resource_system(node->app_num, node->icon_resource_id);
    }
  }

  if (!node->icon) {
    // If we failed to load the app's icon or it didn't have one, use the default. This will either
    // be NULL or an actual icon...both are fine. And no need to clip the default icon
    node->icon = source->default_icon;
    return;
  }

  // Clip the icon down if needed
  static const GRect icon_clip = {{0, 0}, {32, 32}};
  grect_clip(&node->icon->bounds, &icon_clip);
}

static void prv_unload_list_item_icon(const AppMenuDataSource *source, AppMenuNode *node) {
  // Don't destroy the default icon here, we'll destroy it later.
  if (node->icon && node->icon != source->default_icon) {
    gbitmap_destroy(node->icon);
    node->icon = nullptr;
  }
}

static void prv_load_list_if_needed(AppMenuDataSource *source) {
  if (source->is_list_loaded) {
    return;
  }
  source->is_list_loaded = true;

  PBL_ASSERTN(!source->order_storage);
  source->order_storage = app_order_read_order();

  if (source->sort_mode == AppMenuSortMode_RecentlyUsed) {
    source->usage = app_usage_storage_read();
  }

  app_install_enumerate_entries(prv_app_enumerate_callback, source);

  if (source->order_storage != nullptr) {
    app_free(source->order_storage);
    source->order_storage = nullptr;
  }
  if (source->usage != NULL) {
    app_free(source->usage);
    source->usage = NULL;
  }
  prv_update_recommended(source);
}

static void prv_free_node(const AppMenuDataSource *source, AppMenuNode *node) {
  prv_unload_list_item_icon(source, node);
  app_free(node->name);
  app_free(node);
}

static void prv_unload_node(const AppMenuDataSource *source, AppMenuNode *node) {
  list_remove((ListNode *)node, (ListNode **)&source->list, nullptr);
  prv_free_node(source, node);
}

static AppMenuNode *prv_create_node(const AppInstallEntry *entry) {
  AppMenuNode *node = app_malloc_check(sizeof(AppMenuNode));
  *node = (AppMenuNode){
    .install_id = entry->install_id,
    .app_num = app_install_get_app_icon_bank(entry),
    .icon_resource_id = app_install_entry_get_icon_resource_id(entry),
    .uuid = entry->uuid,
    .color = entry->color,
    .visibility = entry->visibility,
    .sdk_version = entry->sdk_version,
    .record_order = entry->record_order,
  };

  uint8_t len;
  const char *app_name = app_install_get_custom_app_name(node->install_id);
  if (!app_name) {
    app_name = entry->name;
  }

  len = strlen(app_name) + 1;
  node->name = app_malloc_check(len);
  strncpy(node->name, app_name, len);
  return node;
}

static void add_app_with_install_id(const AppInstallEntry *entry, AppMenuDataSource *source) {
  if (source->is_list_loaded == false) {
    return;
  }

  prv_sorted_add(source, prv_create_node(entry));
}

static void prv_free_recommended(AppMenuDataSource *source) {
  for (uint8_t i = 0; i < source->num_recommended; i++) {
    prv_free_node(source, source->recommended[i]);
  }
  source->num_recommended = 0;
}

static bool prv_is_recommendable(AppMenuDataSource *source, AppInstallEntry *entry) {
  const AppMenuFilterCallback filter =
      source->callbacks.recommended_filter ?: source->callbacks.filter;
  return (!filter || filter(source, entry));
}

//! Looks the recommended apps up again: installs and uninstalls change which ones are shown
static void prv_update_recommended(AppMenuDataSource *source) {
  prv_free_recommended(source);
  if (!source->is_list_loaded) {
    return;
  }
  for (uint8_t i = 0; i < source->num_recommended_uuids; i++) {
    AppInstallEntry entry;
    const AppInstallId install_id = app_install_get_id_for_uuid(&source->recommended_uuids[i]);
    if ((install_id == INSTALL_ID_INVALID) ||
        !app_install_get_entry_for_install_id(install_id, &entry) ||
        !prv_is_recommendable(source, &entry)) {
      continue;
    }
    bool repeated = false;
    for (uint8_t j = 0; j < source->num_recommended; j++) {
      repeated |= (source->recommended[j]->install_id == install_id);
    }
    if (!repeated) {
      source->recommended[source->num_recommended++] = prv_create_node(&entry);
    }
  }
}

static AppMenuNode *prv_find_node_with_install_id(const AppInstallId install_id,
                                                  const AppMenuDataSource *const source) {
  AppMenuNode *node = source->list;
  while (node != nullptr) {
    if (node->install_id == install_id) {
      return node;
    } else {
      node = (AppMenuNode *)list_get_next((ListNode *)node);
    }
  }
  return nullptr;
}

//! @return True if there was app with install_id was found and removed from the list.
static bool remove_app_with_install_id(const AppInstallId install_id, AppMenuDataSource *source) {
  if (source->is_list_loaded == false) {
    return false;
  }

  AppMenuNode *node = prv_find_node_with_install_id(install_id, source);
  if (node == nullptr) {
    return false;
  }

  prv_unload_node(source, node);
  return true;
}

////////////////////
// public interface

void app_menu_data_source_init(AppMenuDataSource *source,
                               const AppMenuDataSourceCallbacks *callbacks,
                               void *callback_context) {
  PBL_ASSERTN(source != nullptr);
  *source = (AppMenuDataSource){
    .callback_context = callback_context,
  };
  if (callbacks) {
    source->callbacks = *callbacks;
  }

  // Register callbacks for app_install_manager updates:
  static const AppInstallCallback s_app_install_callbacks[NUM_INSTALL_EVENT_TYPES] = {
    [APP_AVAILABLE] = prv_app_added_callback,
    [APP_REMOVED] = prv_app_removed_callback,
    [APP_UPGRADED] = prv_app_removed_callback,
    [APP_ICON_NAME_UPDATED] = prv_app_icon_name_updated_callback,
    [APP_DB_CLEARED] = prv_app_db_cleared_callback,
  };
  source->app_install_callback_node = (struct AppInstallCallbackNode){
    .data = source,
    .callbacks = s_app_install_callbacks,
  };
  app_install_register_callback(&source->app_install_callback_node);
}

void app_menu_data_source_deinit(AppMenuDataSource *source) {
  app_install_deregister_callback(&source->app_install_callback_node);
  prv_free_recommended(source);
  source->num_recommended_uuids = 0;
  // Free the AppMenuNodes:
  AppMenuNode *node = source->list;
  while (node != nullptr) {
    AppMenuNode *const next = (AppMenuNode *)list_get_next((ListNode *)node);
    prv_unload_node(source, node);
    node = next;
  }

  if (source->default_icon) {
    gbitmap_destroy(source->default_icon);
  }

  source->callbacks.changed = nullptr;
  source->is_list_loaded = false;
}

void app_menu_data_source_set_sort_mode(AppMenuDataSource *source, AppMenuSortMode sort_mode) {
  if (sort_mode >= AppMenuSortModeCount) {
    sort_mode = AppMenuSortMode_Default;
  }
  if (source->sort_mode == sort_mode) {
    return;
  }
  source->sort_mode = sort_mode;
  if (!source->is_list_loaded) {
    return;
  }

  AppUsageList *usage =
      (sort_mode == AppMenuSortMode_RecentlyUsed) ? app_usage_storage_read() : NULL;

  // Re-insert every node with the new comparator
  AppMenuNode *node = source->list;
  source->list = NULL;
  while (node) {
    AppMenuNode *const next = (AppMenuNode *)list_get_next((ListNode *)node);
    node->node = (ListNode){0};
    if (sort_mode == AppMenuSortMode_RecentlyUsed) {
      node->last_used = app_usage_list_get_last_used(usage, &node->uuid);
    }
    source->list = (AppMenuNode *)list_sorted_add(&source->list->node, &node->node,
                                                  prv_get_comparator(source), true /* ascending */);
    node = next;
  }
  app_free(usage);

  prv_alert_data_source_changed(source);
}

void app_menu_data_source_set_recommended(AppMenuDataSource *source, const Uuid *uuids,
                                          uint8_t count) {
  source->num_recommended_uuids = PBL_MIN(count, DREW_APP_RECOMMEND_MAX);
  if (uuids) {
    memcpy(source->recommended_uuids, uuids, source->num_recommended_uuids * sizeof(Uuid));
  } else {
    source->num_recommended_uuids = 0;
  }
  if (source->is_list_loaded) {
    prv_update_recommended(source);
    prv_alert_data_source_changed(source);
  }
}

uint16_t app_menu_data_source_get_recommended_count(AppMenuDataSource *source) {
  prv_load_list_if_needed(source);
  return source->num_recommended;
}

AppMenuNode *app_menu_data_source_get_recommended_node_at_index(AppMenuDataSource *source,
                                                                uint16_t index) {
  prv_load_list_if_needed(source);
  return (index < source->num_recommended) ? source->recommended[index] : nullptr;
}

void app_menu_data_source_enable_icons(AppMenuDataSource *source, uint32_t fallback_icon_id) {
  // should only call this once, and should be passed in a valid resource id.
  PBL_ASSERTN(source->default_icon == nullptr && fallback_icon_id != RESOURCE_ID_INVALID);

  source->show_icons = true;
  // The return value will be a valid GBitmap* or NULL (because of an OOM that shouldn't ever happen
  // We will handle both gracefully.
  source->default_icon = gbitmap_create_with_resource_system(SYSTEM_APP, fallback_icon_id);
}

static uint16_t prv_transform_index(AppMenuDataSource *source, uint16_t index) {
  if (source->callbacks.transform_index) {
    return source->callbacks.transform_index(source, index, source->callback_context);
  }
  return index;
}

AppMenuNode *app_menu_data_source_get_node_at_index(AppMenuDataSource *source, uint16_t row_index) {
  prv_load_list_if_needed(source);
  return (AppMenuNode *)list_get_at((ListNode *)source->list,
                                    prv_transform_index(source, row_index));
}

uint16_t app_menu_data_source_get_count(AppMenuDataSource *source) {
  prv_load_list_if_needed(source);
  return list_count((ListNode *)source->list);
}

uint16_t app_menu_data_source_get_index_of_app_with_install_id(AppMenuDataSource *source,
                                                               AppInstallId install_id) {
  prv_load_list_if_needed(source);
  AppMenuNode *node = source->list;
  uint16_t index = 0;
  while (node != nullptr) {
    if (node->install_id == install_id) {
      return prv_transform_index(source, index);
    }
    node = (AppMenuNode *)list_get_next((ListNode *)node);
    ++index;
  }
  return MENU_INDEX_NOT_FOUND;
}

GBitmap *app_menu_data_source_get_node_icon(AppMenuDataSource *source, AppMenuNode *node) {
  if (!node->icon && source->show_icons) {
    // If the icon is currently NULL and we should be showing icons, load the icon
    prv_load_list_item_icon(source, node);
  }
  // Will return the icon if it exists, or NULL if one doesn't.
  return node->icon;
}

void app_menu_data_source_draw_row(AppMenuDataSource *source, GContext *ctx, Layer *cell_layer,
                                   MenuIndex *cell_index) {
  AppMenuNode *node = app_menu_data_source_get_node_at_index(source, cell_index->row);
  // Will return an icon or NULL depending on if icons are enabled.
  GBitmap *bitmap = app_menu_data_source_get_node_icon(source, node);
  const GCompOp op = (gbitmap_get_format(bitmap) == GBitmapFormat1Bit) ? GCompOpTint : GCompOpSet;
  graphics_context_set_compositing_mode(ctx, op);
  menu_cell_basic_draw(ctx, cell_layer, node->name, nullptr, bitmap);
}
