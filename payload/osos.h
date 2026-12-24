/* SPDX-License-Identifier: GPL-3.0-only */

#ifndef CFW_OSOS_H
#define CFW_OSOS_H

#include "../rvx-sdk/osos-2.0.5.h"

#ifndef __ASSEMBLER__
#include <stddef.h>
#include <stdint.h>

/* Native action handlers receive this argument when queried for support. */

/* Apple's libstdc++ string stores one pointer and owns its backing storage. */
struct osos_string {
    char *data;
};

static inline void osos_string_destroy(struct osos_string *string)
{
    typedef void (*fn)(struct osos_string *);
    ((fn)ADDR_CppString_Destroy)(string);
}

/* Copy resource data into the bank's override map. */
static inline void osos_resource_set(void *bank, uint32_t type, uint32_t id,
                                     const void *data, uint32_t size)
{
    typedef void (*fn)(void *, uint32_t, uint32_t, const void *, uint32_t);
    ((fn)ADDR_ResourceBank_SetResource)(bank, type, id, data, size);
}

static inline void *osos_resource_get(void *bank, uint32_t type, uint32_t id,
                                      uint32_t *size)
{
    typedef void *(*fn)(void *, uint32_t, uint32_t, uint32_t *);
    return ((fn)ADDR_ResourceBank_GetResource)(bank, type, id, size);
}

static inline void *osos_ui_resources(void)
{
    typedef void *(*fn)(void);
    return ((fn)ADDR_UI_GetResourceService)();
}

static inline uintptr_t osos_ui_string(uint32_t id)
{
    typedef uintptr_t (*fn)(void *, uint32_t);
    return ((fn)ADDR_ResourceService_GetString)(osos_ui_resources(), id);
}

static inline uintptr_t osos_ui_bitmap(uint32_t id)
{
    typedef uintptr_t (*fn)(void *, uint32_t);
    return ((fn)ADDR_ResourceService_GetBitmap)(osos_ui_resources(), id);
}

static inline uintptr_t osos_settings_on_off(int enabled)
{
    return osos_ui_string(enabled ? RES_Settings_On_String : RES_Settings_Off_String);
}

enum {
    OSOS_PROPERTY_STRING = Property_String,
    OSOS_PROPERTY_COUNT = Property_Count,
    OSOS_NOTIFY_NONE = Notify_None,
    OSOS_NOTIFY_ALL = Notify_All,
};

static inline void osos_model_notify(void *model, uint32_t type, uint32_t property)
{
    typedef void (*fn)(void *, uint32_t, uint32_t);
    uintptr_t *vtable = *(uintptr_t **)model;
    ((fn)vtable[Model_notify_method / 4])(model, type, property);
}

static inline void *osos_ui_service_get(uint32_t id)
{
    typedef void *(*fn)(uint32_t);
    return ((fn)ADDR_UI_FindServiceById)(id);
}

static inline void *osos_now_playing_model(void)
{
    typedef void *(*interface_fn)(void *, uint32_t);
    void *service = osos_ui_service_get(Service_NowPlaying);
    if (!service)
        return 0;
    uintptr_t *vtable = *(uintptr_t **)service;
    return ((interface_fn)vtable[Service_interface_method / 4])(service,
                                                                Interface_Model);
}

static inline void *osos_settings_model(void *controller)
{
    return *(void **)((unsigned char *)controller +
                      SettingsMenuListController_settings_model);
}

static inline int osos_settings_property(void *model, uint32_t type, uint32_t property,
                                         uintptr_t *out)
{
    typedef int (*fn)(void *, uint32_t, uint32_t, uintptr_t *);
    return ((fn)ADDR_SettingsModel_GetProperty)(model, type, property, out);
}

static inline int osos_settings_action(void *controller, const char *action,
                                       uint32_t argument)
{
    typedef int (*fn)(void *, const char *, uint32_t);
    return ((fn)ADDR_Settings_HandleAction)(controller, action, argument);
}

#include "native/graphics.h"

/* Media items are non-owning views of a record. */
struct osos_media_record;

struct osos_media_item {
    uintptr_t *vtable;
    void *entry;
    struct osos_media_record *record;
    uint32_t reserved[3];
};

struct osos_player;

struct osos_context_menu;

_Static_assert(offsetof(struct osos_media_item, record) == MediaItem_record,
               "Media item record");
_Static_assert(sizeof(struct osos_media_item) == MediaItem_bytes, "Media item layout");

static inline uintptr_t osos_method(void *object, unsigned int offset)
{
    return (*(uintptr_t **)object)[offset / 4];
}

static inline struct osos_player *osos_player_get(void)
{
    typedef struct osos_player *(*get_instance)(void);
    return ((get_instance)ADDR_MediaPlayer_GetInstance)();
}

static inline int osos_media_item_valid(struct osos_media_item *item)
{
    typedef int (*fn)(struct osos_media_item *);
    return ((fn)ADDR_MediaItem_IsValid)(item);
}

static inline void osos_context_menu_append(struct osos_context_menu *menu,
                                            uint32_t label, const char *action,
                                            uint32_t flags)
{
    typedef void (*append)(struct osos_context_menu *, uint32_t, const char *,
                           uint32_t);
    ((append)ADDR_ContextMenuItems_Append)(menu, label, action, flags);
}

static inline void *osos_genius_get(void)
{
    typedef void *(*fn)(void);
    return ((fn)ADDR_Genius_GetInstance)();
}

static inline int osos_genius_map_row(void *genius, int row)
{
    typedef int (*fn)(void *, int);
    return ((fn)ADDR_Genius_MapVisibleRow)(genius, row);
}

static inline void osos_media_item_init_record(struct osos_media_item *item,
                                               struct osos_media_record *record)
{
    typedef struct osos_media_item *(*fn)(struct osos_media_item *,
                                          struct osos_media_record *, uint8_t);
    ((fn)ADDR_MediaItem_InitFromRecord)(item, record, 0);
}

static inline void osos_media_item_init(struct osos_media_item *item)
{
    osos_media_item_init_record(item, NULL);
}

static inline void osos_genius_get_item(void *genius, int row,
                                        struct osos_media_item *item)
{
    typedef void (*fn)(void *, int, struct osos_media_item *);
    ((fn)ADDR_Genius_GetItem)(genius, row, item);
}

static inline int osos_song_controller_map_row(void *controller, int row)
{
    typedef int (*fn)(void *, int);
    return ((fn)osos_method(controller, MediaListController_map_visible_row_method))(
        controller, row);
}

static inline void *osos_song_controller_model(void *controller)
{
    typedef void *(*fn)(void *);
    return ((fn)ADDR_LibraryModelRef_Get)((uint8_t *)controller +
                                          MediaListController_model);
}

static inline void osos_song_model_get_item(void *model, int row,
                                            struct osos_media_item *item)
{
    /* Native struct return uses an output pointer before this. */
    typedef void (*fn)(struct osos_media_item *, void *, int);
    ((fn)osos_method(model, SongModel_get_item_method))(item, model, row);
}

static inline void osos_player_current_item(struct osos_player *player,
                                            struct osos_media_item *item)
{
    typedef void (*fn)(struct osos_player *, struct osos_media_item *);
    ((fn)osos_method(player, MediaPlayer_current_item_method))(player, item);
}

struct osos_path {
    uint16_t volume;
    char text[258];
};

#include "native/path.h"

/* Native file modes: 1 reads; 2 opens or creates for writing. */
static inline int osos_file_open(const struct osos_path *path, uint32_t mode,
                                 void **handle)
{
    typedef int (*fn)(const struct osos_path *, uint32_t, uint32_t, void **);
    return ((fn)ADDR_File_OpenLegacyPath)(path, 0x64617461, mode, handle);
}

static inline int osos_file_read(void *handle, void *data, uint32_t bytes,
                                 uint32_t *read)
{
    typedef int (*fn)(void *, void *, uint32_t, uint32_t, uint32_t *);
    return ((fn)ADDR_File_ReadLegacyHandle)(handle, data, bytes, 0, read);
}

static inline int osos_file_write(void *handle, const void *data, uint32_t bytes,
                                  uint32_t *written)
{
    typedef int (*fn)(void *, const void *, uint32_t, uint32_t, uint32_t *);
    return ((fn)ADDR_File_WriteLegacyHandle)(handle, data, bytes, 1, written);
}

static inline int osos_file_size(void *handle, uint32_t *size)
{
    typedef int (*fn)(void *, uint32_t *);
    return ((fn)ADDR_File_GetLegacyHandleSize)(handle, size);
}

static inline int osos_file_seek(void *handle, uint64_t offset, int origin)
{
    typedef int (*fn)(void *, uint64_t, int);
    return ((fn)ADDR_File_SeekLegacyHandle64)(handle, offset, origin);
}

static inline void osos_file_close(void *handle)
{
    typedef int (*fn)(void *);
    ((fn)ADDR_File_CloseLegacyHandle)(handle);
}

/* Deletes a file (or empty directory); returns 0, or -43 when it does not exist. */
static inline int osos_file_delete(const struct osos_path *path)
{
    typedef int (*fn)(const struct osos_path *);
    return ((fn)ADDR_File_DeleteLegacyPath)(path);
}

/* Writes the native Preferences file only when a native setter marked it dirty. */
static inline void osos_preferences_flush(void *preferences)
{
    typedef void (*fn)(void *);
    ((fn)ADDR_Preferences_FlushIfDirty)(preferences);
}

/* Takes the settings model; also resets the main and music menus. */
static inline void osos_reset_all_settings(void *model)
{
    typedef void (*fn)(void *);
    ((fn)ADDR_SettingsModel_ResetAllSettings)(model);
}

/* Resource-screen factories receive name, screen, layout and transition. */
typedef void *(*osos_controller_factory)(const char *, uint32_t, uint32_t, uint32_t);

static inline void *osos_import_alloc(uint32_t bytes)
{
    typedef void *(*fn)(uint32_t);
    return ((fn)ADDR_Heap_AllocateZeroed)(bytes);
}

static inline void osos_import_free(void *allocation)
{
    typedef void (*fn)(void *);
    ((fn)ADDR_Heap_Free)(allocation);
}

static inline void *osos_cpp_new(uint32_t bytes)
{
    typedef void *(*fn)(uint32_t);
    return ((fn)ADDR_Runtime_OperatorNew)(bytes);
}

static inline void osos_string_init_bytes(struct osos_string *string, const void *data,
                                          uint32_t size, void *allocator)
{
    typedef void (*fn)(struct osos_string *, const void *, uint32_t, void *);
    ((fn)ADDR_CppString_InitBytes)(string, data, size, allocator);
}

static inline void osos_string_stream_init(void *stream, struct osos_string *string,
                                           uint32_t mode)
{
    typedef void (*fn)(void *, struct osos_string *, uint32_t);
    ((fn)ADDR_StringInputStream_Init)(stream, string, mode);
}

static inline void osos_string_stream_destroy(void *stream, uint32_t flags,
                                              void *storage)
{
    typedef void (*fn)(void *, uint32_t, void *);
    ((fn)ADDR_StringInputStream_Destroy)(stream, flags, storage);
}

static inline void osos_ui_event_map_read(void *stream, void *map)
{
    typedef void (*fn)(void *, void *);
    ((fn)ADDR_UIEventMap_ReadStream)(stream, map);
}

static inline void osos_ui_load_layout_events(void *layout)
{
    typedef void (*fn)(void *);
    ((fn)ADDR_UI_LoadLayoutEventTables)(layout);
}

static inline void osos_resource_block_append(void *list, void *data, uint32_t size,
                                              uint32_t metadata)
{
    typedef void (*fn)(void *, void *, uint32_t, uint32_t);
    ((fn)ADDR_ResourceBlockList_AppendBorrowedBlock)(list, data, size, metadata);
}

static inline void *osos_ui_selection(void)
{
    typedef void *(*fn)(void);
    return ((fn)ADDR_UI_GetSelectionModel)();
}

/* Select a row of the current layout's list, as TCSettings_EQ does after layout. */
static inline void osos_ui_list_select(uint32_t index)
{
    typedef void *(*view_fn)(void *);
    typedef void *(*interface_fn)(void *, uint32_t);
    typedef void (*select_fn)(void *, uint32_t);
    void *selection = osos_ui_selection();
    void *view = selection
                     ? ((view_fn)osos_method(selection, 0xe4 /* raw: selection view */))(selection)
                     : 0;
    void *list =
        view ? ((interface_fn)ADDR_Object_GetInterface)(view, Interface_List) : 0;
    if (list)
        ((select_fn)osos_method(list, ListInterface_select_method))(list, index);
}

static inline int osos_settings_indexed_property(void *model, uint32_t type,
                                                 uint32_t property, uint32_t index,
                                                 uintptr_t *out)
{
    typedef int (*fn)(void *, uint32_t, uint32_t, uint32_t, uintptr_t *);
    return ((fn)ADDR_SettingsModel_GetIndexedProperty)(model, type, property, index, out);
}

static inline void osos_wheel_decode(void *event)
{
    typedef void (*fn)(void *);
    ((fn)ADDR_WheelEvent_DecodeMotion)(event);
}

static inline uint32_t osos_button_ui_key(void *event)
{
    typedef uint32_t (*fn)(void *);
    return ((fn)ADDR_ButtonEvent_GetUIKeyCode)(event);
}

static inline void *osos_wheel_accumulator_init(void *state, int threshold,
                                                unsigned char accelerate,
                                                uint32_t interval)
{
    typedef void *(*fn)(void *, int, unsigned char, uint32_t);
    return ((fn)ADDR_WheelAccumulator_Init)(state, threshold, accelerate, interval);
}

static inline int osos_wheel_accumulator_step(void *state, int motion, uint32_t speed)
{
    typedef int (*fn)(void *, int, uint32_t);
    return ((fn)ADDR_WheelAccumulator_ConsumeMotion)(state, motion, speed);
}

static inline void osos_wheel_accumulator_reset(void *state)
{
    typedef void (*fn)(void *);
    ((fn)ADDR_WheelAccumulator_Reset)(state);
}

static inline int osos_controller_handle_event(void *controller, void *event)
{
    typedef int (*fn)(void *, void *);
    return ((fn)ADDR_ScreenController_HandleEvent)(controller, event);
}

static inline void *osos_controller_create_screen(const char *name, uint32_t screen,
                                                  uint32_t layout, uint32_t transition)
{
    typedef void *(*fn)(const char *, uint32_t, uint32_t, uint32_t);
    return ((fn)ADDR_ScreenController_CreateNamed)(name, screen, layout, transition);
}

static inline void *osos_controller_registry(void)
{
    typedef void *(*fn)(void);
    return ((fn)ADDR_UI_GetControllerRegistry)();
}

static inline void *osos_create_screen_controller(void *registry, uint32_t screen,
                                                  uint32_t layout, uint32_t transition)
{
    typedef void *(*fn)(void *, uint32_t, uint32_t, uint32_t);
    return ((fn)ADDR_UI_CreateScreenController)(registry, screen, layout, transition);
}

static inline void osos_ui_register_controllers(void *registry, const char *name,
                                                osos_controller_factory ordinary,
                                                osos_controller_factory resource)
{
    typedef void (*fn)(void *, const char *, osos_controller_factory,
                       osos_controller_factory);
    ((fn)ADDR_UI_RegisterControllerFactories)(registry, name, ordinary, resource);
}

static inline uint32_t osos_selection_index(void *selection)
{
    typedef uint32_t (*fn)(void *);
    return ((fn)osos_method(selection, SelectionModel_current_index_method))(selection);
}

static inline void osos_menu_toggle(void *model, unsigned menu, uint32_t index)
{
    typedef void (*fn)(void *, uint32_t);
    fn toggle = menu ? (fn)ADDR_SettingsModel_ToggleMusicMenuItem : (fn)ADDR_SettingsModel_ToggleMainMenuItem;
    toggle(model, index);
}

#include "native/context_menu.h"

static inline void osos_controller_push(void *controller, void *screen)
{
    typedef void (*fn)(void *, void *);
    ((fn)osos_method(controller, ScreenController_push_method))(controller, screen);
}

#include "native/player.h"

#endif
#endif
