#include "pet_p4_protocol.h"


#include "pet_p4_input.h"
#include "pet_p4_lcd.h"
#include "pet_component_network_device.h"
#include "pet_p4_wdt_deadlock.h"
#include "pet_p4_audio.h"
#include "pet_p4_ota.h"
#include "pet_p4_conversation.h"
#include "pet_p4_system_settings.h"
#include "pet_p4_usb_native.h"
#if PET_P4_SYSTEM_WIFI
#include "pet_p4_lan.h"
#include "pet_p4_ble_shortcut.h"
#include "pet_p4_bluetooth_keys.h"
#endif

#include <stddef.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "pet_p4_task_policy.h"
#include "nvs.h"
#include "soc/adc_channel.h"

#include "pet_p4_audio.h"
#include "pet_p4_input_core.h"
#include "pet_p4_renderer.h"
#include "pet_p4_observation.h"
#include "pet_p4_miniapp.h"
#include "pet_p4_media.h"

#if PET_P4_RELEASE_PICO && !PET_P4_BOARD_PICO
#error "A Pico release must enable the Pico bottom-board input pin map"
#endif

#if defined(PET_P4_BOARD_PICO) && PET_P4_BOARD_PICO
/* Same bottom-board header positions as the WIFI6 GPIO50 / GPIO49 pads. */
#define PET_P4_INPUT_SW1_GPIO GPIO_NUM_14
#define PET_P4_INPUT_SW2_GPIO GPIO_NUM_6
#else
#define PET_P4_INPUT_SW1_GPIO GPIO_NUM_50
#define PET_P4_INPUT_SW2_GPIO GPIO_NUM_49
#endif
#define PET_P4_INPUT_SW3_GPIO GPIO_NUM_5
#define PET_P4_INPUT_ENCODER_PRESS_GPIO GPIO_NUM_4
#define PET_P4_INPUT_ENCODER_B_GPIO GPIO_NUM_3
#define PET_P4_INPUT_ENCODER_A_GPIO GPIO_NUM_2
#define PET_P4_INPUT_JOYSTICK_X_GPIO GPIO_NUM_21
#define PET_P4_INPUT_JOYSTICK_Y_GPIO GPIO_NUM_20
#define PET_P4_INPUT_JOYSTICK_X_CHANNEL ADC1_GPIO21_CHANNEL
#define PET_P4_INPUT_JOYSTICK_Y_CHANNEL ADC1_GPIO20_CHANNEL

#define PET_P4_INPUT_SAMPLE_MS 5
#define PET_P4_INPUT_DEBOUNCE_MS 25
#define PET_P4_INPUT_LONG_PRESS_MS 700
#define PET_P4_INPUT_JOYSTICK_ACTIVATION_DELTA 900
#define PET_P4_INPUT_JOYSTICK_RELEASE_DELTA 500
#define PET_P4_INPUT_JOYSTICK_REPEAT_DELAY_MS 350
#define PET_P4_INPUT_JOYSTICK_REPEAT_INTERVAL_MS 140
#define PET_P4_INPUT_QUEUE_LENGTH 32
#define PET_P4_INPUT_NVS_NAMESPACE "pet_input"
#define PET_P4_INPUT_NVS_KEY "config"

typedef struct {
  char event[PET_P4_INPUT_EVENT_MAX];
  char action[PET_P4_INPUT_ACTION_MAX];
  char value[PET_P4_INPUT_VALUE_MAX];
} pet_p4_input_binding_t;

typedef struct {
  uint32_t version;
  uint32_t binding_count;
  pet_p4_input_binding_t bindings[PET_P4_INPUT_MAX_BINDINGS];
} pet_p4_input_config_t;

#define PET_P4_INPUT_LEGACY_BINDINGS 16
#define PET_P4_INPUT_LEGACY_SIZE (offsetof(pet_p4_input_config_t, bindings) + \
  PET_P4_INPUT_LEGACY_BINDINGS * sizeof(pet_p4_input_binding_t))

typedef enum {
  PET_P4_INPUT_CONTROL_SW1,
  PET_P4_INPUT_CONTROL_SW2,
  PET_P4_INPUT_CONTROL_SW3,
  PET_P4_INPUT_CONTROL_ENCODER_PRESS,
  PET_P4_INPUT_CONTROL_ENCODER,
  PET_P4_INPUT_CONTROL_JOYSTICK,
} pet_p4_input_control_t;

typedef enum {
  PET_P4_INPUT_GESTURE_DOWN,
  PET_P4_INPUT_GESTURE_UP,
  PET_P4_INPUT_GESTURE_SHORT_PRESS,
  PET_P4_INPUT_GESTURE_LONG_PRESS,
  PET_P4_INPUT_GESTURE_HOLD_START,
  PET_P4_INPUT_GESTURE_HOLD_END,
  PET_P4_INPUT_GESTURE_ROTATE,
  PET_P4_INPUT_GESTURE_DIRECTION,
  PET_P4_INPUT_GESTURE_REPEAT,
} pet_p4_input_gesture_t;

typedef struct {
  pet_p4_input_control_t control;
  pet_p4_input_gesture_t gesture;
  int delta;
  unsigned long long ts_ms;
} pet_p4_input_event_t;

typedef struct {
  gpio_num_t gpio;
  pet_p4_input_control_t control;
  pet_p4_button_decoder_t decoder;
} pet_p4_input_button_t;

#ifdef ESP_PLATFORM
#include "esp_attr.h"
#elif !defined(EXT_RAM_BSS_ATTR)
#define EXT_RAM_BSS_ATTR
#endif
static const char *TAG = "pet-p4-input";
static QueueHandle_t g_event_queue;
static EXT_RAM_BSS_ATTR pet_p4_input_config_t g_config;
static atomic_bool g_recalibrate_joystick;
static atomic_uint g_dropped_events;
static unsigned int g_event_sequence;
static unsigned int g_input_config_epoch;
static adc_oneshot_unit_handle_t g_joystick_adc;
/* The existing input task is the only model writer. Diagnostics/providers read
 * only completed immutable observations, never these partially updated fields.
 * Dropping a busy diagnostic publication never changes ADC/input behavior. */
static pet_p4_input_joystick_snapshot_t g_joystick_observation_model;
static pet_observation_t g_joystick_observation;

static void joystick_observation_begin(bool ready,int center_x,int center_y) {
  g_joystick_observation_model=(pet_p4_input_joystick_snapshot_t){
    .ready=ready,.center_x=center_x,.center_y=center_y,
    .current_x=center_x,.current_y=center_y,
    .minimum_x=center_x,.maximum_x=center_x,.minimum_y=center_y,.maximum_y=center_y};
  (void)pet_observation_publish(&g_joystick_observation,&g_joystick_observation_model,sizeof(g_joystick_observation_model));
}

static void record_joystick_sample(int x, int y) {
  g_joystick_observation_model.current_x=x;g_joystick_observation_model.current_y=y;
  if(x<g_joystick_observation_model.minimum_x)g_joystick_observation_model.minimum_x=x;
  if(x>g_joystick_observation_model.maximum_x)g_joystick_observation_model.maximum_x=x;
  if(y<g_joystick_observation_model.minimum_y)g_joystick_observation_model.minimum_y=y;
  if(y>g_joystick_observation_model.maximum_y)g_joystick_observation_model.maximum_y=y;
  (void)pet_observation_publish(&g_joystick_observation,&g_joystick_observation_model,sizeof(g_joystick_observation_model));
}

static void copy_text(char *dest, size_t dest_size, const char *src) {
  if (!dest || dest_size == 0) return;
  snprintf(dest, dest_size, "%s", src ? src : "");
}

static const char *json_string(const cJSON *object, const char *key) {
  const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, key);
  return cJSON_IsString(item) ? item->valuestring : "";
}

static bool event_is_allowed(const char *event) {
  static const char *const allowed[] = {
    "button.sw1.short_press",
    "button.sw1.double_press",
    "button.sw1.long_press",
    "button.sw1.hold",
    "button.sw2.short_press",
    "button.sw2.double_press",
    "button.sw2.long_press",
    "button.sw2.hold",
    "button.sw3.short_press",
    "button.sw3.double_press",
    "button.sw3.long_press",
    "button.sw3.hold",
    "button.encoder.short_press",
    "button.encoder.long_press",
    "button.encoder.hold",
    "knob.rotate_cw",
    "knob.rotate_ccw",
    "joystick.up",
    "joystick.down",
  };
  for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i += 1) {
    if (strcmp(event, allowed[i]) == 0) return true;
  }
  return false;
}

static bool action_is_allowed(const char *action) {
  static const char *const allowed[] = {
    "disabled",
    "voice_ptt",
    "voice_key_forward",
    "realtime_chat",
    "agent_enter",
    "agent_prompt",
    "session_next",
    "nav_left", "nav_right",
    "session_previous",
    "session_clear",
    "dsh_interrupt",
    "miniapp_screen_tap",
    "miniapp_screen_long_press",
    "page_toggle",
    "page_enter",
    "page_back",
    "page_main",
    "page_app",
    "component_center",
    "miniapp_action",
    "screen_toggle",
#if PET_P4_SYSTEM_WIFI
    PET_SETTINGS_ACTION,
#endif
  };
  for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i += 1) {
    if (strcmp(action, allowed[i]) == 0) return true;
  }
  return false;
}

static bool binding_is_valid(const pet_p4_input_binding_t *binding) {
  if (!binding
      || strnlen(binding->event, sizeof(binding->event)) >= sizeof(binding->event)
      || strnlen(binding->action, sizeof(binding->action)) >= sizeof(binding->action)
      || strnlen(binding->value, sizeof(binding->value)) >= sizeof(binding->value)
      || !event_is_allowed(binding->event)
      || !action_is_allowed(binding->action)) {
    return false;
  }
  return true;
}

static void add_default_binding(
  pet_p4_input_config_t *config,
  const char *event,
  const char *action,
  const char *value
) {
  if (!config || config->binding_count >= PET_P4_INPUT_MAX_BINDINGS) return;
  pet_p4_input_binding_t *binding = &config->bindings[config->binding_count++];
  copy_text(binding->event, sizeof(binding->event), event);
  copy_text(binding->action, sizeof(binding->action), action);
  copy_text(binding->value, sizeof(binding->value), value);
}

static void load_default_config(pet_p4_input_config_t *config) {
  memset(config, 0, sizeof(*config));
  config->version = PET_P4_INPUT_CONFIG_VERSION;
  add_default_binding(config, "button.sw1.short_press", "page_enter", "");
  add_default_binding(config, "button.sw1.long_press", "disabled", "");
  add_default_binding(config, "button.sw1.hold", "voice_ptt", "");
  add_default_binding(config, "button.sw2.short_press", "component_center", "");
  add_default_binding(config, "button.sw2.long_press", "realtime_chat", "");
  add_default_binding(config, "button.sw2.hold", "disabled", "");
  add_default_binding(config, "button.sw3.short_press", "page_back", "");
#if PET_P4_SYSTEM_WIFI
  add_default_binding(config, "button.sw3.long_press", PET_SETTINGS_ACTION, "");
#else
  add_default_binding(config, "button.sw3.long_press", "disabled", "");
#endif
  add_default_binding(config, "button.sw3.hold", "disabled", "");
  add_default_binding(config, "button.encoder.short_press", "page_enter", "");
  add_default_binding(config, "button.encoder.long_press", "screen_toggle", "");
  add_default_binding(config, "button.encoder.hold", "disabled", "");
  add_default_binding(config, "knob.rotate_cw", "nav_right", "");
  add_default_binding(config, "knob.rotate_ccw", "nav_left", "");
  add_default_binding(config, "joystick.up", "session_previous", "");
  add_default_binding(config, "joystick.down", "session_next", "");
}

static bool config_bindings_are_valid(const pet_p4_input_config_t *config) {
  if (!config || config->binding_count > PET_P4_INPUT_MAX_BINDINGS) {
    return false;
  }
  for (uint32_t i = 0; i < config->binding_count; i += 1) {
    if (!binding_is_valid(&config->bindings[i])) return false;
  }
  return true;
}

static bool config_is_valid(const pet_p4_input_config_t *config) {
  return config
    && config->version == PET_P4_INPUT_CONFIG_VERSION
    && config_bindings_are_valid(config);
}

static void migrate_default_binding(
  pet_p4_input_config_t *config,
  const char *event,
  const char *old_action,
  const char *old_value,
  const char *new_action,
  const char *new_value
) {
  if (!config) return;
  for (uint32_t i = 0; i < config->binding_count; i += 1) {
    pet_p4_input_binding_t *binding = &config->bindings[i];
    if (strcmp(binding->event, event) != 0
        || strcmp(binding->action, old_action) != 0
        || strcmp(binding->value, old_value) != 0) {
      continue;
    }
    copy_text(binding->action, sizeof(binding->action), new_action);
    copy_text(binding->value, sizeof(binding->value), new_value);
    return;
  }
}

static bool migrate_v2_config(pet_p4_input_config_t *config) {
  if (!config || config->version != 2 || !config_bindings_are_valid(config)) return false;

  // Version 2 shipped two successive default layouts. Only values matching
  // either old default are rewritten; unrelated user mappings stay intact.
  migrate_default_binding(config, "button.sw1.short_press", "page_toggle", "", "disabled", "");
  migrate_default_binding(config, "button.sw1.short_press", "agent_enter", "", "disabled", "");
  migrate_default_binding(config, "button.sw2.short_press", "agent_enter", "", "disabled", "");
  migrate_default_binding(
    config,
    "button.sw2.short_press",
    "agent_prompt",
    "继续当前任务并给出下一步。",
    "disabled",
    ""
  );
  migrate_default_binding(config, "button.sw3.short_press", "disabled", "", "component_center", "");
  migrate_default_binding(
    config,
    "button.sw3.long_press",
    "agent_prompt",
    "继续当前任务并给出下一步。",
    "disabled",
    ""
  );
  migrate_default_binding(config, "knob.rotate_cw", "disabled", "", "session_next", "");
  migrate_default_binding(config, "knob.rotate_ccw", "disabled", "", "session_previous", "");
  config->version = 3;
  return true;
}

static bool migrate_v3_config(pet_p4_input_config_t *config) {
  if (!config || config->version != 3 || !config_bindings_are_valid(config)) return false;

  // Rewrite only bindings that still match version 3 defaults. User mappings
  // on all other gestures remain untouched.
  migrate_default_binding(
    config,
    "button.sw2.short_press",
    "disabled",
    "",
    "component_center",
    ""
  );
  migrate_default_binding(
    config,
    "button.sw3.short_press",
    "component_center",
    "",
    "page_back",
    ""
  );
  migrate_default_binding(
    config,
    "button.encoder.long_press",
    "page_back",
    "",
    "disabled",
    ""
  );
  config->version = 4;
  return true;
}

static bool migrate_v4_config(pet_p4_input_config_t *config) {
  if (!config || config->version != 4 || !config_bindings_are_valid(config)) return false;

  // Version 5 adds the two directions that did not exist on the encoder.
  // Old left/right/press bindings keep their event names and user actions.
  add_default_binding(config, "joystick.up", "disabled", "");
  add_default_binding(config, "joystick.down", "disabled", "");
  config->version = 5;
  return true;
}

static bool migrate_v5_config(pet_p4_input_config_t *config) {
  if (!config || config->version != 5 || !config_bindings_are_valid(config)) return false;

  // Version 6 promotes the unchanged SW1 short-press default to Confirm.
  // Rewrite only the former default so explicit user mappings remain intact.
  migrate_default_binding(
    config,
    "button.sw1.short_press",
    "disabled",
    "",
    "page_enter",
    ""
  );
  config->version = 6;
  return true;
}

static bool migrate_v6_config(pet_p4_input_config_t *config) {
  if (!config || config->version != 6 || !config_bindings_are_valid(config)) return false;

  // Version 7 swaps only the shipped SW1/SW3 navigation defaults. Explicit
  // user mappings on either switch and every unrelated gesture stay intact.
  migrate_default_binding(
    config,
    "button.sw1.short_press",
    "page_enter",
    "",
    "page_back",
    ""
  );
  migrate_default_binding(
    config,
    "button.sw3.short_press",
    "page_back",
    "",
    "page_enter",
    ""
  );
  config->version = 7;
  return true;
}

static bool migrate_v7_config(pet_p4_input_config_t *config) {
  if (!config || config->version != 7 || !config_bindings_are_valid(config)) return false;

  // Version 8 restores SW1 as Confirm and moves the global Back action to
  // SW3. Rewrite only the shipped version-7 values so unrelated user
  // mappings remain untouched.
  migrate_default_binding(
    config,
    "button.sw1.short_press",
    "page_back",
    "",
    "page_enter",
    ""
  );
  migrate_default_binding(
    config,
    "button.sw3.short_press",
    "page_enter",
    "",
    "page_back",
    ""
  );
  config->version = 8;
  return true;
}

static bool migrate_v8_config(pet_p4_input_config_t *config) {
  if (!config || config->version != 8 || !config_bindings_are_valid(config)) return false;

  // Version 9 makes the two vertical joystick directions useful in the
  // top-level UI. Only the shipped Unbound values are rewritten; an existing
  // custom action on either direction is preserved.
  migrate_default_binding(
    config,
    "joystick.up",
    "disabled",
    "",
    "session_previous",
    ""
  );
  migrate_default_binding(
    config,
    "joystick.down",
    "disabled",
    "",
    "session_next",
    ""
  );
  config->version = 9;
  return true;
}

static bool migrate_v9_config(pet_p4_input_config_t *config) {
  if (!config || config->version != 9 || !config_bindings_are_valid(config)) return false;

  // Version 10 splits the former session previous/next rotary defaults into
  // the current Agent navigation actions. Joystick Up/Down keep selecting
  // Sessions in this version.
  migrate_default_binding(config, "knob.rotate_ccw", "session_previous", "", "nav_left", "");
  migrate_default_binding(config, "knob.rotate_cw", "session_next", "", "nav_right", "");
  config->version = 10;
  return true;
}

static bool migrate_v10_config(pet_p4_input_config_t *config) {
  if (!config || config->version != 10 || !config_bindings_are_valid(config)) return false;

  // Version 11 moves the shipped joystick-centre long press from Unbound to
  // the screen toggle. Rewrite only the exact v10 default so an explicit
  // mapping on that gesture remains intact.
  migrate_default_binding(
    config,
    "button.encoder.long_press",
    "disabled",
    "",
    "screen_toggle",
    ""
  );
  config->version = PET_P4_INPUT_CONFIG_VERSION;
  return true;
}

static bool migrate_input_config(pet_p4_input_config_t *config) {
  if (!config) return false;
  if (config->version == 2 && !migrate_v2_config(config)) return false;
  if (config->version == 3 && !migrate_v3_config(config)) return false;
  if (config->version == 4 && !migrate_v4_config(config)) return false;
  if (config->version == 5 && !migrate_v5_config(config)) return false;
  if (config->version == 6 && !migrate_v6_config(config)) return false;
  if (config->version == 7 && !migrate_v7_config(config)) return false;
  if (config->version == 8 && !migrate_v8_config(config)) return false;
  if (config->version == 9 && !migrate_v9_config(config)) return false;
  if (config->version == 10 && !migrate_v10_config(config)) return false;
  return config->version == PET_P4_INPUT_CONFIG_VERSION && config_bindings_are_valid(config);
}

static esp_err_t persist_config(const pet_p4_input_config_t *config) {
  nvs_handle_t handle;
  esp_err_t err = nvs_open(PET_P4_INPUT_NVS_NAMESPACE, NVS_READWRITE, &handle);
  if (err != ESP_OK) return err;
  const size_t size = config->binding_count <= PET_P4_INPUT_LEGACY_BINDINGS
    ? PET_P4_INPUT_LEGACY_SIZE : sizeof(*config);
  err = nvs_set_blob(handle, PET_P4_INPUT_NVS_KEY, config, size);
  if (err == ESP_OK) err = nvs_commit(handle);
  nvs_close(handle);
  return err;
}

static void load_persisted_config(void) {
  nvs_handle_t handle;
  pet_p4_input_config_t stored = {0};
  size_t size = sizeof(stored);
  load_default_config(&g_config);
  if (nvs_open(PET_P4_INPUT_NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) return;
  esp_err_t err = nvs_get_blob(handle, PET_P4_INPUT_NVS_KEY, &stored, &size);
  nvs_close(handle);
  if (err != ESP_OK || (size != sizeof(stored) &&
      (size != PET_P4_INPUT_LEGACY_SIZE || stored.binding_count > PET_P4_INPUT_LEGACY_BINDINGS))) return;
  if (config_is_valid(&stored)) {
    g_config = stored;
    ESP_LOGI(TAG, "restored %u input bindings from NVS", (unsigned int) g_config.binding_count);
  } else {
    const uint32_t stored_version = stored.version;
    if (!migrate_input_config(&stored)) {
      ESP_LOGW(TAG, "ignored input config version %u", (unsigned int) stored_version);
      return;
    }
    esp_err_t persist_err = persist_config(&stored);
    g_config = stored;
    if (persist_err == ESP_OK) {
      ESP_LOGI(
        TAG,
        "migrated %u input bindings from config v%u",
        (unsigned int) g_config.binding_count,
        (unsigned int) stored_version
      );
    } else {
      ESP_LOGW(TAG, "using migrated input config without persistence: %s", esp_err_to_name(persist_err));
    }
  }
}

static pet_p4_input_binding_t *find_binding(pet_p4_input_config_t *config, const char *event) {
  if (!config || !event) return NULL;
  for (uint32_t i = 0; i < config->binding_count; i += 1) {
    if (strcmp(config->bindings[i].event, event) == 0) return &config->bindings[i];
  }
  return NULL;
}

static const pet_p4_input_binding_t *active_binding(const char *event) {
  return find_binding(&g_config, event);
}

static bool apply_binding_json(pet_p4_input_config_t *config, const cJSON *item, char *error, size_t error_size) {
  const char *event = json_string(item, "event");
  const char *action = json_string(item, "action");
  const char *value = json_string(item, "value");
  if (!event_is_allowed(event)) {
    snprintf(error, error_size, "unsupported input event: %s", event);
    return false;
  }
  if (!action_is_allowed(action)) {
    snprintf(error, error_size, "unsupported input action: %s", action);
    return false;
  }
  if (strcmp(action, "voice_key_forward") == 0 &&
      (strncmp(event, "button.", 7) != 0 || strstr(event, ".hold") != NULL ||
       !pet_p4_native_voice_key_profile_valid(value))) {
    snprintf(error, error_size, "unsupported voice shortcut binding");
    return false;
  }
  if (strlen(value) >= PET_P4_INPUT_VALUE_MAX) {
    snprintf(error, error_size, "input action value exceeds %d bytes", PET_P4_INPUT_VALUE_MAX - 1);
    return false;
  }
  pet_p4_input_binding_t *binding = find_binding(config, event);
  if (!binding) {
    if (config->binding_count >= PET_P4_INPUT_MAX_BINDINGS) {
      snprintf(error, error_size, "too many input bindings");
      return false;
    }
    binding = &config->bindings[config->binding_count++];
    memset(binding, 0, sizeof(*binding));
    copy_text(binding->event, sizeof(binding->event), event);
  }
  copy_text(binding->action, sizeof(binding->action), action);
  copy_text(binding->value, sizeof(binding->value), value);
  return true;
}

static void send_config_ack(
  pet_p4_send_line_fn send_line,
  void *ctx,
  bool legacy,
  const char *request_id,
  bool ok,
  unsigned int binding_count,
  const char *error
) {
  if (!send_line) return;
  cJSON *root = cJSON_CreateObject();
  cJSON *payload = cJSON_CreateObject();
  char *line;
  if (!root || !payload) {
    cJSON_Delete(root);
    cJSON_Delete(payload);
    return;
  }
  cJSON_AddStringToObject(root, "topic", legacy ? "button-config-ack" : "input/config-ack");
  cJSON_AddStringToObject(payload, "requestId", request_id ? request_id : "");
  cJSON_AddBoolToObject(payload, "ok", ok);
  cJSON_AddNumberToObject(payload, "version", PET_P4_INPUT_CONFIG_VERSION);
  cJSON_AddNumberToObject(payload, "bindingCount", binding_count);
  cJSON_AddBoolToObject(payload, "persisted", ok);
  if (error && error[0]) {
    cJSON_AddStringToObject(payload, "error", error);
    cJSON_AddStringToObject(payload, "message", error);
  } else {
    cJSON_AddStringToObject(payload, "message", "input config written");
  }
  cJSON_AddItemToObject(root, "payload", payload);
  line = cJSON_PrintUnformatted(root);
  if (line && send_line) send_line(line, ctx);
  cJSON_free(line);
  cJSON_Delete(root);
}

bool pet_p4_input_handle_config(
  const cJSON *payload,
  bool legacy_button_config,
  pet_p4_send_line_fn send_line,
  void *ctx
) {
  const char *request_id = json_string(payload, "requestId");
  const cJSON *bindings = cJSON_GetObjectItemCaseSensitive(payload, "bindings");
  const cJSON *reset = cJSON_GetObjectItemCaseSensitive(payload, "reset");
  pet_p4_input_config_t *next = heap_caps_malloc(
    sizeof(*next),
    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
  );
  char error[128] = {0};

  if (!request_id[0]) request_id = json_string(payload, "request_id");
  if (!next) next = malloc(sizeof(*next));
  if (!next) {
    snprintf(error, sizeof(error), "input config allocation failed");
    send_config_ack(send_line, ctx, legacy_button_config, request_id, false, 0, error);
    return false;
  }
  load_default_config(next);
  if (!cJSON_IsTrue(reset)) {
    if (!cJSON_IsArray(bindings)) {
      snprintf(error, sizeof(error), "bindings array is required");
      free(next);
      send_config_ack(send_line, ctx, legacy_button_config, request_id, false, 0, error);
      return false;
    }
    const cJSON *item;
    cJSON_ArrayForEach(item, bindings) {
      if (!cJSON_IsObject(item) || !apply_binding_json(next, item, error, sizeof(error))) {
        if (!error[0]) snprintf(error, sizeof(error), "invalid input binding");
        free(next);
        send_config_ack(send_line, ctx, legacy_button_config, request_id, false, 0, error);
        return false;
      }
    }
  }

  esp_err_t err = persist_config(next);
  if (err != ESP_OK) {
    snprintf(error, sizeof(error), "persist input config failed: %s", esp_err_to_name(err));
    free(next);
    send_config_ack(send_line, ctx, legacy_button_config, request_id, false, 0, error);
    return false;
  }
  g_config = *next;
  ++g_input_config_epoch;
  free(next);
  send_config_ack(
    send_line,
    ctx,
    legacy_button_config,
    request_id,
    true,
    (unsigned int) g_config.binding_count,
    NULL
  );
  ESP_LOGI(TAG, "applied %u input bindings", (unsigned int) g_config.binding_count);
  return true;
}

cJSON *pet_p4_input_config_state(const cJSON *request, const char *board_device_id) {
  const char *request_id = json_string(request, "requestId");
  const char *voice_button = "";
  bool voice_enabled = false;
  cJSON *payload = cJSON_CreateObject();
  cJSON *config = cJSON_CreateObject();
  cJSON *bindings = cJSON_CreateArray();
  if (!payload || !config || !bindings) {
    cJSON_Delete(payload);
    cJSON_Delete(config);
    cJSON_Delete(bindings);
    return NULL;
  }

  for (uint32_t i = 0; i < g_config.binding_count; i += 1) {
    const pet_p4_input_binding_t *binding = &g_config.bindings[i];
    cJSON *item = cJSON_CreateObject();
    if (!item) {
      cJSON_Delete(payload);
      cJSON_Delete(config);
      cJSON_Delete(bindings);
      return NULL;
    }
    cJSON_AddStringToObject(item, "event", binding->event);
    cJSON_AddStringToObject(item, "action", binding->action);
    cJSON_AddStringToObject(item, "value", binding->value);
    cJSON_AddItemToArray(bindings, item);
    if (!voice_enabled && strcmp(binding->action, "voice_ptt") == 0) {
      voice_enabled = true;
      voice_button = binding->event;
    }
  }

  cJSON_AddNumberToObject(config, "version", PET_P4_INPUT_CONFIG_VERSION);
  cJSON_AddBoolToObject(config, "voiceEnabled", voice_enabled);
  cJSON_AddStringToObject(config, "voiceButton", voice_button);
  cJSON_AddItemToObject(config, "bindings", bindings);
  cJSON_AddStringToObject(payload, "requestId", request_id);
  cJSON_AddBoolToObject(payload, "ok", true);
  cJSON_AddStringToObject(payload, "boardDeviceId", board_device_id ? board_device_id : "");
  cJSON_AddStringToObject(payload, "runtime", "esp-p4");
  cJSON_AddNumberToObject(payload, "bindingCount", g_config.binding_count);
  cJSON_AddItemToObject(payload, "config", config);
  return payload;
}

bool pet_p4_input_send_config_state(
  const cJSON *request,
  const char *board_device_id,
  pet_p4_send_line_fn send_line,
  void *ctx
) {
  cJSON *payload = pet_p4_input_config_state(request, board_device_id);
  cJSON *root = cJSON_CreateObject();
  if (!root || !payload) {
    cJSON_Delete(root);
    cJSON_Delete(payload);
    return false;
  }
  cJSON_AddStringToObject(root, "topic", "input/config-state");
  cJSON_AddItemToObject(root, "payload", payload);

  char *line = cJSON_PrintUnformatted(root);
  const bool sent = line && send_line;
  if (sent) send_line(line, ctx);
  cJSON_free(line);
  cJSON_Delete(root);
  return sent;
}

static const char *control_name(pet_p4_input_control_t control) {
  switch (control) {
    case PET_P4_INPUT_CONTROL_SW1: return "key.1";
    case PET_P4_INPUT_CONTROL_SW2: return "key.2";
    case PET_P4_INPUT_CONTROL_SW3: return "key.3";
    case PET_P4_INPUT_CONTROL_ENCODER_PRESS: return "encoder.press";
    case PET_P4_INPUT_CONTROL_ENCODER: return "encoder";
    case PET_P4_INPUT_CONTROL_JOYSTICK: return "joystick";
    default: return "unknown";
  }
}

static const char *button_event_prefix(pet_p4_input_control_t control) {
  switch (control) {
    case PET_P4_INPUT_CONTROL_SW1: return "button.sw1";
    case PET_P4_INPUT_CONTROL_SW2: return "button.sw2";
    case PET_P4_INPUT_CONTROL_SW3: return "button.sw3";
    case PET_P4_INPUT_CONTROL_ENCODER_PRESS: return "button.encoder";
    default: return "";
  }
}

static void queue_event(
  pet_p4_input_control_t control,
  pet_p4_input_gesture_t gesture,
  int delta
) {
  pet_p4_input_event_t event = {
    .control = control,
    .gesture = gesture,
    .delta = delta,
    .ts_ms = (unsigned long long) (esp_timer_get_time() / 1000ULL),
  };
  if (!g_event_queue || xQueueSend(g_event_queue, &event, 0) != pdTRUE) {
    atomic_fetch_add_explicit(&g_dropped_events, 1, memory_order_relaxed);
  }
}

static void queue_button_flags(pet_p4_input_control_t control, uint8_t flags) {
#if PET_P4_SYSTEM_WIFI
  if (flags & PET_P4_BUTTON_EVENT_LONG_PRESS) pet_p4_lan_voice_button(control, true);
  if (flags & PET_P4_BUTTON_EVENT_UP) pet_p4_lan_voice_button(control, false);
#endif
  if (flags & PET_P4_BUTTON_EVENT_DOWN) queue_event(control, PET_P4_INPUT_GESTURE_DOWN, 0);
  if (flags & PET_P4_BUTTON_EVENT_SHORT_PRESS) queue_event(control, PET_P4_INPUT_GESTURE_SHORT_PRESS, 0);
  if (flags & PET_P4_BUTTON_EVENT_LONG_PRESS) {
    queue_event(control, PET_P4_INPUT_GESTURE_LONG_PRESS, 0);
    queue_event(control, PET_P4_INPUT_GESTURE_HOLD_START, 0);
  }
  if (flags & PET_P4_BUTTON_EVENT_LONG_RELEASE) {
    queue_event(control, PET_P4_INPUT_GESTURE_HOLD_END, 0);
  }
  if (flags & PET_P4_BUTTON_EVENT_UP) queue_event(control, PET_P4_INPUT_GESTURE_UP, 0);
}

static bool read_joystick_axes(int *x, int *y) {
  if (!g_joystick_adc || !x || !y) return false;
  return adc_oneshot_read(g_joystick_adc, PET_P4_INPUT_JOYSTICK_X_CHANNEL, x) == ESP_OK
    && adc_oneshot_read(g_joystick_adc, PET_P4_INPUT_JOYSTICK_Y_CHANNEL, y) == ESP_OK;
}

static bool calibrate_joystick_center(int *center_x, int *center_y) {
  long long sum_x = 0;
  long long sum_y = 0;
  int samples = 0;
  for (int i = 0; i < PET_P4_JOYSTICK_CALIBRATION_SAMPLES; i += 1) {
    int x;
    int y;
    if (read_joystick_axes(&x, &y)) {
      sum_x += x;
      sum_y += y;
      samples += 1;
    }
    vTaskDelay(pdMS_TO_TICKS(2));
  }
  bool valid = pet_p4_joystick_calibrate_center(sum_x, sum_y, samples, center_x, center_y);
  if (valid) {
    ESP_LOGI(TAG, "joystick center calibrated x=%d y=%d samples=%d", *center_x, *center_y, samples);
  } else {
    ESP_LOGW(TAG, "joystick disabled: invalid center x=%d y=%d samples=%d; connect and center joystick, then reboot",
             *center_x, *center_y, samples);
  }
  return valid;
}

static void input_task(void *arg) {
  (void) arg;
  pet_p4_input_button_t buttons[] = {
    {.gpio = PET_P4_INPUT_SW1_GPIO, .control = PET_P4_INPUT_CONTROL_SW1},
    {.gpio = PET_P4_INPUT_SW2_GPIO, .control = PET_P4_INPUT_CONTROL_SW2},
    {.gpio = PET_P4_INPUT_SW3_GPIO, .control = PET_P4_INPUT_CONTROL_SW3},
    {.gpio = PET_P4_INPUT_ENCODER_PRESS_GPIO, .control = PET_P4_INPUT_CONTROL_ENCODER_PRESS},
  };
  pet_p4_rotary_decoder_t rotary;
  pet_p4_joystick_decoder_t joystick;
  int joystick_center_x;
  int joystick_center_y;
  TickType_t last_wake;

  for (size_t i = 0; i < sizeof(buttons) / sizeof(buttons[0]); i += 1) {
    pet_p4_button_decoder_init(
      &buttons[i].decoder,
      gpio_get_level(buttons[i].gpio) == 0,
      PET_P4_INPUT_DEBOUNCE_MS,
      PET_P4_INPUT_LONG_PRESS_MS
    );
  }
  pet_p4_rotary_decoder_init(
    &rotary,
    gpio_get_level(PET_P4_INPUT_ENCODER_A_GPIO),
    gpio_get_level(PET_P4_INPUT_ENCODER_B_GPIO),
    4
  );
  bool joystick_calibrated = calibrate_joystick_center(&joystick_center_x, &joystick_center_y);
  joystick_observation_begin(joystick_calibrated,joystick_center_x,joystick_center_y);
  pet_p4_joystick_decoder_init(
    &joystick,
    joystick_center_x,
    joystick_center_y,
    PET_P4_INPUT_JOYSTICK_ACTIVATION_DELTA,
    PET_P4_INPUT_JOYSTICK_RELEASE_DELTA,
    PET_P4_INPUT_JOYSTICK_REPEAT_DELAY_MS,
    PET_P4_INPUT_JOYSTICK_REPEAT_INTERVAL_MS
  );
  last_wake = xTaskGetTickCount();

  while (true) {
    pet_p4_wdt_deadlock_feed(PET_DEADLOCK_INPUT);
    if (atomic_exchange(&g_recalibrate_joystick, false)) {
      joystick_calibrated = calibrate_joystick_center(&joystick_center_x, &joystick_center_y);
      joystick_observation_begin(joystick_calibrated, joystick_center_x, joystick_center_y);
      pet_p4_joystick_decoder_init(
        &joystick,
        joystick_center_x,
        joystick_center_y,
        PET_P4_INPUT_JOYSTICK_ACTIVATION_DELTA,
        PET_P4_INPUT_JOYSTICK_RELEASE_DELTA,
        PET_P4_INPUT_JOYSTICK_REPEAT_DELAY_MS,
        PET_P4_INPUT_JOYSTICK_REPEAT_INTERVAL_MS
      );
      last_wake = xTaskGetTickCount();
    }
    for (size_t i = 0; i < sizeof(buttons) / sizeof(buttons[0]); i += 1) {
      uint8_t flags = pet_p4_button_decoder_update(
        &buttons[i].decoder,
        gpio_get_level(buttons[i].gpio) == 0,
        PET_P4_INPUT_SAMPLE_MS
      );
      queue_button_flags(buttons[i].control, flags);
    }

    pet_p4_rotary_direction_t direction = pet_p4_rotary_decoder_update(
      &rotary,
      gpio_get_level(PET_P4_INPUT_ENCODER_A_GPIO),
      gpio_get_level(PET_P4_INPUT_ENCODER_B_GPIO)
    );
    if (direction != PET_P4_ROTARY_NONE) {
      queue_event(PET_P4_INPUT_CONTROL_ENCODER, PET_P4_INPUT_GESTURE_ROTATE, (int) direction);
    }
    int joystick_x;
    int joystick_y;
    if (read_joystick_axes(&joystick_x, &joystick_y)) {
      record_joystick_sample(joystick_x, joystick_y);
      // An invalid startup calibration stays disarmed until reboot. Continue
      // sampling for diagnostics, but never generate directions from floating pins.
      pet_p4_joystick_direction_t previous_direction=joystick.direction;
      pet_p4_joystick_direction_t joystick_direction = joystick_calibrated ? pet_p4_joystick_decoder_update(
        &joystick,
        joystick_x,
        joystick_y,
        PET_P4_INPUT_SAMPLE_MS
      ) : PET_P4_JOYSTICK_CENTER;
      if (joystick_direction != PET_P4_JOYSTICK_CENTER) {
        queue_event(
          PET_P4_INPUT_CONTROL_JOYSTICK,
          previous_direction==joystick_direction?PET_P4_INPUT_GESTURE_REPEAT:PET_P4_INPUT_GESTURE_DIRECTION,
          (int) joystick_direction
        );
      }else if(previous_direction!=PET_P4_JOYSTICK_CENTER&&joystick.direction==PET_P4_JOYSTICK_CENTER){
        queue_event(PET_P4_INPUT_CONTROL_JOYSTICK,PET_P4_INPUT_GESTURE_DIRECTION,PET_P4_JOYSTICK_CENTER);
      }
    }
    vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(PET_P4_INPUT_SAMPLE_MS));
  }
}

esp_err_t pet_p4_input_init(void) {
#if PET_P4_SYSTEM_WIFI
  pet_ble_keyboard_load();
#endif
  gpio_config_t config = {
    .pin_bit_mask = (1ULL << PET_P4_INPUT_SW1_GPIO)
      | (1ULL << PET_P4_INPUT_SW2_GPIO)
      | (1ULL << PET_P4_INPUT_SW3_GPIO)
      | (1ULL << PET_P4_INPUT_ENCODER_PRESS_GPIO)
      | (1ULL << PET_P4_INPUT_ENCODER_A_GPIO)
      | (1ULL << PET_P4_INPUT_ENCODER_B_GPIO),
    .mode = GPIO_MODE_INPUT,
    .pull_up_en = GPIO_PULLUP_ENABLE,
    .pull_down_en = GPIO_PULLDOWN_DISABLE,
    .intr_type = GPIO_INTR_DISABLE,
  };
  adc_oneshot_unit_init_cfg_t adc_unit_config = {
    .unit_id = ADC_UNIT_1,
    .ulp_mode = ADC_ULP_MODE_DISABLE,
  };
  adc_oneshot_chan_cfg_t adc_channel_config = {
    .atten = ADC_ATTEN_DB_12,
    .bitwidth = ADC_BITWIDTH_DEFAULT,
  };
  esp_err_t err = adc_oneshot_new_unit(&adc_unit_config, &g_joystick_adc);
  if (err != ESP_OK) return err;
  err = adc_oneshot_config_channel(
    g_joystick_adc,
    PET_P4_INPUT_JOYSTICK_X_CHANNEL,
    &adc_channel_config
  );
  if (err == ESP_OK) {
    err = adc_oneshot_config_channel(
      g_joystick_adc,
      PET_P4_INPUT_JOYSTICK_Y_CHANNEL,
      &adc_channel_config
    );
  }
  if (err == ESP_OK) err = gpio_config(&config);
  if (err != ESP_OK) {
    adc_oneshot_del_unit(g_joystick_adc);
    g_joystick_adc = NULL;
    return err;
  }

  load_persisted_config();
  g_event_queue = xQueueCreate(PET_P4_INPUT_QUEUE_LENGTH, sizeof(pet_p4_input_event_t));
  if (!g_event_queue) {
    adc_oneshot_del_unit(g_joystick_adc);
    g_joystick_adc = NULL;
    return ESP_ERR_NO_MEM;
  }
  if (xTaskCreate(input_task, "pet_p4_input", 4096, NULL, PET_P4_INPUT_TASK_PRIORITY, NULL) != pdPASS) {
    vQueueDelete(g_event_queue);
    g_event_queue = NULL;
    adc_oneshot_del_unit(g_joystick_adc);
    g_joystick_adc = NULL;
    return ESP_ERR_NO_MEM;
  }
  ESP_LOGI(
    TAG,
    "inputs ready sw1=%d sw2=%d sw3=%d center_key=%d enc_b=%d enc_a=%d joy_x=%d joy_y=%d",
    PET_P4_INPUT_SW1_GPIO,
    PET_P4_INPUT_SW2_GPIO,
    PET_P4_INPUT_SW3_GPIO,
    PET_P4_INPUT_ENCODER_PRESS_GPIO,
    PET_P4_INPUT_ENCODER_B_GPIO,
    PET_P4_INPUT_ENCODER_A_GPIO,
    PET_P4_INPUT_JOYSTICK_X_GPIO,
    PET_P4_INPUT_JOYSTICK_Y_GPIO
  );
  return ESP_OK;
}

esp_err_t pet_p4_input_reset_config(void) {
  pet_p4_input_config_t defaults;
  load_default_config(&defaults);
  esp_err_t err = persist_config(&defaults);
  if (err == ESP_OK) {
    g_config = defaults;
    atomic_store(&g_recalibrate_joystick, true);
  }
  return err;
}

static void send_input_event(
  pet_p4_runtime_state_t *state,
  pet_p4_send_line_fn send_line,
  void *ctx,
  const pet_p4_input_event_t *event,
  const char *event_name,
  const char *gesture,
  const pet_p4_input_binding_t *binding,
  const char *action_override,
  bool handled_locally
) {
  const char *resolved_action = action_override && action_override[0]
    ? action_override
    : (binding ? binding->action : "disabled");
  char *line;
#if PET_P4_SYSTEM_WIFI
  if (state && !handled_locally && !strcmp(resolved_action, "page_enter") &&
      gesture && !strcmp(gesture, "short_press") &&
      !strcmp(state->screen_page, "main") && !state->session_voice_active &&
      !state->approval_active && !state->asset_transfer_active && !pet_p4_ota_transfer_active() &&
      !pet_p4_conversation_active(state) && !pet_p4_audio_conversation_active() &&
      state->lan_client_connected) {
    const uint64_t lan_now = (uint64_t)(esp_timer_get_time() / 1000);
    if (!pet_p4_state_usb_client_connected(state, lan_now) &&
        pet_p4_lan_voice_confirm(event->ts_ms, lan_now)) {
      return;
    }
  }
  if (state && !strcmp(resolved_action, "realtime_chat") &&
      pet_p4_lan_realtime_press(state, event->ts_ms, (uint64_t)(esp_timer_get_time() / 1000))) {
    return;
  }
#endif
  cJSON *root = cJSON_CreateObject();
  cJSON *payload = cJSON_CreateObject();
  if (!root || !payload) {
    cJSON_Delete(root);
    cJSON_Delete(payload);
    return;
  }
  cJSON_AddStringToObject(root, "topic", "input/event");
  cJSON_AddNumberToObject(payload, "version", PET_P4_INPUT_CONFIG_VERSION);
  cJSON_AddNumberToObject(payload, "seq", ++g_event_sequence);
  cJSON_AddStringToObject(payload, "boardDeviceId", state ? state->board_device_id : "");
  cJSON_AddStringToObject(payload, "control", control_name(event->control));
  cJSON_AddStringToObject(payload, "gesture", gesture ? gesture : "");
  cJSON_AddNumberToObject(payload, "delta", event->delta);
  cJSON_AddStringToObject(payload, "event", event_name ? event_name : "");
  cJSON_AddStringToObject(payload, "context", state ? state->screen_page : "main");
  cJSON_AddStringToObject(payload, "action", resolved_action);
  bool confirm_voice = false;
  uint64_t now = 0;
  pet_voice_feedback_t *const voice = state ? &state->voice_feedback : NULL;
  if (voice && (voice->token || voice->blocks_unscoped_confirm)
      && !handled_locally && !strcmp(resolved_action, "page_enter")) {
    now = (uint64_t)esp_timer_get_time() / 1000;
    confirm_voice = gesture && !strcmp(gesture, "short_press")
      && !strcmp(state->screen_page, "main") && !state->session_voice_active
      && !state->approval_active && !state->asset_transfer_active && !pet_p4_ota_transfer_active()
      && !pet_p4_conversation_active(state) && !pet_p4_audio_conversation_active()
      && pet_p4_state_usb_client_connected(state, now)
      && pet_voice_feedback_can_confirm(voice, event->ts_ms, now);
    if (!cJSON_AddBoolToObject(payload, "voiceDraftVisible", confirm_voice)
        || (confirm_voice && (!cJSON_AddStringToObject(payload, "voiceUtteranceId", voice->capture_id)
          || !cJSON_AddNumberToObject(payload, "voiceFeedbackToken", voice->token)))) {
      cJSON_Delete(payload);
      cJSON_Delete(root);
      return;
    }
  }
  if (state && (!strcmp(resolved_action, "nav_left") || !strcmp(resolved_action, "nav_right"))) {
    cJSON_AddStringToObject(payload, "agentId", state->current_session_agent);
    cJSON_AddStringToObject(payload, "bootId", pet_p4_boot_identity());
  }
  if (state
      && (strcmp(resolved_action, "session_next") == 0
          || strcmp(resolved_action, "session_previous") == 0)
      && state->current_session_index > 0
      && state->current_session_index <= state->session_queue_count) {
    const pet_p4_session_queue_item_t *selected =
      &state->session_queue[state->current_session_index - 1];
    cJSON_AddStringToObject(payload, "sessionId", selected->id);
    cJSON_AddStringToObject(payload, "agentId", state->current_session_agent);
    cJSON_AddStringToObject(payload, "sessionTitle", selected->title);
    cJSON_AddNumberToObject(payload, "sessionIndex", state->current_session_index);
    cJSON_AddNumberToObject(payload, "sessionCount", state->session_queue_count);
  }
  if (binding && binding->value[0]) cJSON_AddStringToObject(payload, "value", binding->value);
  cJSON_AddBoolToObject(payload, "handledLocally", handled_locally);
  cJSON_AddNumberToObject(payload, "tsMs", (double) event->ts_ms);
  cJSON_AddNumberToObject(
    payload,
    "dropped",
    atomic_load_explicit(&g_dropped_events, memory_order_relaxed)
  );
  cJSON_AddItemToObject(root, "payload", payload);
  line = cJSON_PrintUnformatted(root);
  if (line && send_line) {
    if (confirm_voice) pet_voice_feedback_confirmed(&state->voice_feedback, now);
    send_line(line, ctx);
  }
  cJSON_free(line);
  cJSON_Delete(root);
}

/* R5 DSH approval: exactly one decision per pending request, then clear. */
static void send_approval_decision(
  pet_p4_send_line_fn send_line,
  void *ctx,
  const char *request_id,
  bool allow
) {
  cJSON *root = cJSON_CreateObject();
  cJSON *payload = cJSON_CreateObject();
  char *line;
  if (!root || !payload) {
    cJSON_Delete(root);
    cJSON_Delete(payload);
    return;
  }
  cJSON_AddStringToObject(root, "topic", "approval/decision");
  cJSON_AddStringToObject(payload, "requestId", request_id ? request_id : "");
  cJSON_AddStringToObject(payload, "decision", allow ? "allow" : "deny");
  cJSON_AddStringToObject(payload, "source", "esp32");
  cJSON_AddItemToObject(root, "payload", payload);
  line = cJSON_PrintUnformatted(root);
  if (line && send_line) send_line(line, ctx);
  cJSON_free(line);
  cJSON_Delete(root);
}

/* Resolve an approval decision from the configured button bindings rather than
 * physical button IDs: the global confirm action ("page_enter") allows and the
 * global cancel/back action ("page_back") denies. This follows the user's
 * button configuration automatically. */
static bool approval_decision_for_event(
  const pet_p4_input_event_t *event,
  bool *allow
) {
  char event_name[PET_P4_INPUT_EVENT_MAX];
  const char *prefix;
  const pet_p4_input_binding_t *binding;
  if (!event || !allow || event->gesture != PET_P4_INPUT_GESTURE_SHORT_PRESS) {
    return false;
  }
  prefix = button_event_prefix(event->control);
  if (!prefix[0]) return false;
  snprintf(event_name, sizeof(event_name), "%s.short_press", prefix);
  binding = active_binding(event_name);
  if (!binding) return false;
  if (strcmp(binding->action, "page_enter") == 0) {
    *allow = true;
    return true;
  }
  if (strcmp(binding->action, "page_back") == 0) {
    *allow = false;
    return true;
  }
  return false;
}

/* While the DSH approval modal is up, physical input is modal too: the
 * configured confirm/enter gesture allows, the configured cancel/back gesture
 * denies, and every other gesture is swallowed. Holds/long presses can never
 * decide. A short press clears the pending request before the next event is
 * dequeued, so a duplicated press cannot produce a second decision. */
static bool handle_approval_input(
  pet_p4_runtime_state_t *state,
  pet_p4_send_line_fn send_line,
  void *ctx,
  const pet_p4_input_event_t *event
) {
  char request_id[PET_P4_APPROVAL_REQUEST_ID_MAX] = {0};
  bool allow = false;
  if (!state || !event || !state->approval_active) return false;
  if (pet_p4_lcd_screen_off() && event->gesture == PET_P4_INPUT_GESTURE_SHORT_PRESS) {
    // Never leave the user deciding an invisible permission prompt. The first
    // press restores the panel and the modal remains pending for the next one.
    (void) pet_p4_lcd_set_screen_off(false);
    return true;
  }
  if (event->gesture == PET_P4_INPUT_GESTURE_HOLD_END && state->session_voice_active) {
    /* A voice hold that began before the modal must not leave capture running
     * now that its release is swallowed by the modal. */
    state->session_voice_active = false;
#if PET_P4_SYSTEM_WIFI
    if (state->session_voice_lan_button) {
      state->session_voice_lan_button = 0;
      pet_p4_lan_voice_cancel();
    } else
#endif
    (void) pet_p4_audio_capture_stop();
  }
  if (event->gesture != PET_P4_INPUT_GESTURE_SHORT_PRESS) return true;
  if (!approval_decision_for_event(event, &allow)) return true;
  if (!pet_p4_state_decide_approval(
        state,
        event->ts_ms,
        request_id,
        sizeof(request_id)
      )) {
    /* Expired modal: the pending state was dropped without a late decision. */
    (void) pet_p4_audio_play_event_cue("permission_expired");
    state->last_update_ms = event->ts_ms;
    return true;
  }
  send_approval_decision(send_line, ctx, request_id, allow);
  (void) pet_p4_audio_play_event_cue(
    allow ? "permission_approved" : "permission_denied"
  );
  state->last_update_ms = event->ts_ms;
  return true;
}

static bool apply_local_action(
  pet_p4_runtime_state_t *state,
  const pet_p4_input_binding_t *binding,
  unsigned long long ts_ms,
  char *action_override,
  size_t action_override_size
) {
  if (!binding || strcmp(binding->action, "disabled") == 0) return true;
  if (!state) return false;
  if (strcmp(binding->action, "screen_toggle") == 0) {
    (void) pet_p4_lcd_set_screen_off(!pet_p4_lcd_screen_off());
    state->last_update_ms = ts_ms;
    return true;
  }
  if (strcmp(binding->action, "session_clear") == 0) {
    memset(state->session_queue, 0, sizeof(state->session_queue));
    state->session_queue_count = 0;
    state->current_session_index = 0;
    state->current_session_count = 0;
    state->current_session_title[0] = '\0';
    state->current_session_notice[0] = '\0';
    state->session_notice_until_ms = 0;
    // Clearing conversation cards must not hide an ongoing voice hold.
    state->last_update_ms = ts_ms;
    return true;
  }
  const bool horizontal = !strcmp(binding->action, "nav_left") || !strcmp(binding->action, "nav_right");
  if (horizontal || strcmp(binding->action, "session_next") == 0
      || strcmp(binding->action, "session_previous") == 0) {
    const bool main_open = strcmp(state->screen_page, "main") == 0;
    const bool center_open = strcmp(state->screen_page, "components") == 0;
    if (!main_open && !center_open) return false;
    const int direction = (!strcmp(binding->action, "nav_left") || !strcmp(binding->action, "session_previous")) ? -1 : 1;
    if (center_open) {
      if (!pet_p4_miniapp_catalog_move(direction)) return false;
      copy_text(action_override, action_override_size, "component_select");
      state->last_update_ms = ts_ms;
      return true;
    }
    if (state->session_voice_active || pet_p4_conversation_active(state) || pet_p4_audio_conversation_active()
        || (state->voice_feedback.phase >= PET_VOICE_LISTENING && state->voice_feedback.phase <= PET_VOICE_SUBMITTING)) {
      copy_text(state->current_session_notice, sizeof(state->current_session_notice), "请先完成当前语音");
      state->session_notice_until_ms = ts_ms + 1600;
      copy_text(action_override, action_override_size, "navigation_blocked");
      return true;
    }
    if (horizontal) {
#if PET_P4_SYSTEM_WIFI
      pet_p4_lan_select_session(state, direction);
#endif
      return true;
    }
    if (state->session_queue_count == 0) return false;
    unsigned int selected = state->current_session_index > 0
      ? state->current_session_index - 1
      : 0;
    if (selected >= state->session_queue_count) selected = 0;
    if (direction < 0) {
      selected = selected == 0 ? state->session_queue_count - 1 : selected - 1;
    } else {
      selected = (selected + 1) % state->session_queue_count;
    }
    state->current_session_index = selected + 1;
    state->current_session_count = state->session_queue_count;
    copy_text(
      state->current_session_id,
      sizeof(state->current_session_id),
      state->session_queue[selected].id
    );
    copy_text(
      state->current_session_title,
      sizeof(state->current_session_title),
      state->session_queue[selected].title
    );
#if PET_P4_SYSTEM_WIFI
    pet_p4_lan_select_session(state, 0);
#endif
    state->last_update_ms = ts_ms;
    return true;
  }
  if (strcmp(binding->action, "page_toggle") == 0) {
    const bool app_open = strcmp(state->screen_page, "app") == 0;
    const bool center_open = strcmp(state->screen_page, "components") == 0;
    if (!app_open && !center_open) pet_p4_miniapp_catalog_focus_active();
    copy_text(
      state->screen_page,
      sizeof(state->screen_page),
      app_open ? "components" : (center_open ? "main" : "components")
    );
    state->last_update_ms = ts_ms;
    return true;
  }
  if (strcmp(binding->action, "page_enter") == 0) {
    if (strcmp(state->screen_page, "app") == 0) return false;
    if (strcmp(state->screen_page, "components") == 0) {
      pet_p4_miniapp_activation_request_t activation = pet_p4_miniapp_activation_request_selected();
      if (activation == PET_MINIAPP_ACTIVATION_REJECTED) return false;
      if (activation == PET_MINIAPP_ACTIVATION_READY) {
        pet_p4_miniapp_sync_stats(&state->stats);
        copy_text(state->screen_page, sizeof(state->screen_page), "app");
      } else copy_text(action_override, action_override_size, "component_open_pending");
    } else return false;
    state->last_update_ms = ts_ms;
    return true;
  }
  if (strcmp(binding->action, "page_back") == 0) {
    const bool app_open = strcmp(state->screen_page, "app") == 0;
    const bool center_open = strcmp(state->screen_page, "components") == 0;
    if (!app_open && !center_open) return false;
    if (app_open) pet_p4_miniapp_catalog_focus_active();
    copy_text(
      state->screen_page,
      sizeof(state->screen_page),
      app_open ? "components" : "main"
    );
    state->last_update_ms = ts_ms;
    return true;
  }
  if (strcmp(binding->action, "page_main") == 0) {
    copy_text(state->screen_page, sizeof(state->screen_page), "main");
    state->last_update_ms = ts_ms;
    return true;
  }
  if (strcmp(binding->action, "component_center") == 0) {
    const bool main_open = strcmp(state->screen_page, "main") == 0;
    const bool center_open = strcmp(state->screen_page, "components") == 0;
    if (!main_open && !center_open) return false;
    if (main_open) pet_p4_miniapp_catalog_focus_active();
    copy_text(
      state->screen_page,
      sizeof(state->screen_page),
      center_open ? "main" : "components"
    );
    state->last_update_ms = ts_ms;
    return true;
  }
  if (strcmp(binding->action, "page_app") == 0) {
    if (!pet_p4_miniapp_active()) return false;
    copy_text(state->screen_page, sizeof(state->screen_page), "app");
    state->last_update_ms = ts_ms;
    return true;
  }
  if (strcmp(binding->action, "miniapp_action") == 0) {
    if (strcmp(state->screen_page, "app") != 0 || !binding->value[0]) return false;
    if (!pet_p4_miniapp_dispatch_action(binding->value, ts_ms)) return false;
    copy_text(action_override, action_override_size, binding->value);
    state->last_update_ms = ts_ms;
    return true;
  }
  const char *miniapp_event = NULL;
  if (strcmp(binding->action, "miniapp_screen_tap") == 0) {
    miniapp_event = "screen.region.tap";
  } else if (strcmp(binding->action, "miniapp_screen_long_press") == 0) {
    miniapp_event = "screen.region.long_press";
  }
  if (miniapp_event) {
    if (strcmp(state->screen_page, "app") != 0) return false;
    if (!pet_p4_miniapp_dispatch_input(
          miniapp_event,
          ts_ms,
          action_override,
          action_override_size
        )) return false;
    state->last_update_ms = ts_ms;
    return true;
  }
  return false;
}

static bool component_system_action(const char *action) {
  return action
    && (
      strcmp(action, "page_toggle") == 0
      || strcmp(action, "session_next") == 0
      || !strcmp(action, "nav_left") || !strcmp(action, "nav_right")
      || strcmp(action, "session_previous") == 0
      || strcmp(action, "page_enter") == 0
      || strcmp(action, "page_back") == 0
      || strcmp(action, "page_main") == 0
      || strcmp(action, "page_app") == 0
      || strcmp(action, "component_center") == 0
    );
}

static const pet_p4_input_binding_t *active_global_priority_binding(
  const pet_p4_runtime_state_t *state,
  const char *event_name
) {
  if (!state) return NULL;
  const pet_p4_input_binding_t *binding = active_binding(event_name);
  // Realtime is global, including component lists. It must win over a package
  // action even when the user remaps it away from the factory SW2 long press.
  if (binding && strcmp(binding->action, "realtime_chat") == 0) return binding;
  return binding && strcmp(state->screen_page, "app") == 0
    && strcmp(binding->action, "page_back") == 0 ? binding : NULL;
}

static bool dispatch_component_binding_event(
  pet_p4_runtime_state_t *state,
  pet_p4_send_line_fn send_line,
  void *ctx,
  const pet_p4_input_event_t *event,
  const char *event_name,
  const char *gesture
) {
  pet_p4_input_binding_t binding = {0};
  char component_action[PET_P4_MINIAPP_ACTION_MAX] = {0};
  char action_override[PET_P4_MINIAPP_ACTION_MAX] = {0};
  bool handled_locally;
  if (!state || strcmp(state->screen_page, "app") != 0) return false;
  if (!pet_p4_miniapp_resolve_input(
        event_name,
        component_action,
        sizeof(component_action)
      )) return false;

  // Component packages own gameplay actions only. Older packages may still
  // contain page_main/page_back records; ignore those records so the current
  // persisted global exit mapping remains the single navigation authority.
  if (component_system_action(component_action)) return false;

  copy_text(binding.event, sizeof(binding.event), event_name);
  copy_text(binding.action, sizeof(binding.action), "miniapp_action");
  copy_text(binding.value, sizeof(binding.value), component_action);
  handled_locally = apply_local_action(
    state,
    &binding,
    event->ts_ms,
    action_override,
    sizeof(action_override)
  );
  send_input_event(
    state,
    send_line,
    ctx,
    event,
    event_name,
    gesture,
    &binding,
    action_override,
    handled_locally
  );
  return true;
}

static void send_ignored_component_event(
  pet_p4_runtime_state_t *state,
  pet_p4_send_line_fn send_line,
  void *ctx,
  const pet_p4_input_event_t *event,
  const char *event_name,
  const char *gesture
) {
  pet_p4_input_binding_t ignored_binding = {0};
  copy_text(ignored_binding.event, sizeof(ignored_binding.event), event_name);
  copy_text(ignored_binding.action, sizeof(ignored_binding.action), "disabled");
  send_input_event(
    state,
    send_line,
    ctx,
    event,
    event_name,
    gesture,
    &ignored_binding,
    "",
    true
  );
}

static void dispatch_binding_event(
  pet_p4_runtime_state_t *state,
  pet_p4_send_line_fn send_line,
  void *ctx,
  const pet_p4_input_event_t *event,
  const char *event_name,
  const char *gesture
) {
  const pet_p4_input_binding_t *binding = active_binding(event_name);
  bool allow_screen_toggle = true;
#if PET_P4_SYSTEM_WIFI
  // Settings owns its navigation gestures while the modal page is open.
  allow_screen_toggle = !pet_settings_active(state);
#endif
#if PET_P4_EVENTS
  if (state && !strcmp(state->screen_page, PET_ALARM_PAGE)) allow_screen_toggle = false;
#endif
  if (state && !strcmp(state->screen_page, "touch_test")) allow_screen_toggle = false;
  const bool screen_off = pet_p4_lcd_screen_off();
  const bool screen_toggle_action = binding
    && strcmp(binding->action, "screen_toggle") == 0;
  bool component_owns_toggle = false;
  if (screen_toggle_action && state && !strcmp(state->screen_page, "app")) {
    // An open component keeps the mapping it declared for this gesture.
    component_owns_toggle = pet_p4_miniapp_has_input(event_name);
  }
  if (screen_off && screen_toggle_action) {
    // The same configured gesture that blanked the panel restores it. Consume
    // the press and its repeats so the hidden page never changes underneath.
    if (event->gesture != PET_P4_INPUT_GESTURE_REPEAT) {
      (void) pet_p4_lcd_set_screen_off(false);
      if (state) state->last_update_ms = event->ts_ms;
      send_input_event(
        state,
        send_line,
        ctx,
        event,
        event_name,
        gesture,
        binding,
        "screen_toggle",
        true
      );
    }
    return;
  }
  if (!screen_off && allow_screen_toggle && screen_toggle_action
      && !component_owns_toggle) {
    // Repeats belong to the same physical hold that already blanked the panel.
    if (event->gesture != PET_P4_INPUT_GESTURE_REPEAT) {
      (void) pet_p4_lcd_set_screen_off(true);
      if (state) state->last_update_ms = event->ts_ms;
      send_input_event(
        state,
        send_line,
        ctx,
        event,
        event_name,
        gesture,
        binding,
        "screen_toggle",
        true
      );
    }
    return;
  }
  if (pet_p4_conversation_active(state)) {
    // The realtime mode owns input: never move/confirm/send into an Agent session.
    if (binding && (!strcmp(binding->action, "realtime_chat") || !strcmp(binding->action, "page_back"))) {
      pet_p4_input_binding_t exit = *binding;
      copy_text(exit.action, sizeof(exit.action), "realtime_chat");
      send_input_event(state, send_line, ctx, event, event_name, gesture, &exit, "", false);
      return;
    }
    if (!strcmp(event_name, "joystick.up") || !strcmp(event_name, "knob.rotate_ccw"))
      pet_p4_conversation_move(state, -1, event->ts_ms);
    else if (!strcmp(event_name, "joystick.down") || !strcmp(event_name, "knob.rotate_cw"))
      pet_p4_conversation_move(state, 1, event->ts_ms);
    send_ignored_component_event(state, send_line, ctx, event, event_name, gesture);
    return;
  }
#if PET_P4_EVENTS
  if (state && !strcmp(state->screen_page, PET_ALARM_PAGE)) {
    if (!pet_p4_state_approval_pending(state,event->ts_ms)) {
      if (!strcmp(event_name,"button.encoder.short_press")) pet_local_program_toggle();
      if (!strcmp(event_name,"button.sw1.short_press")) pet_local_alarm_choose(PET_ALARM_ALERT);
      if (!strcmp(event_name,"button.sw2.short_press")) pet_local_alarm_choose(PET_ALARM_COUNT);
      if (!strcmp(event_name,"button.sw3.short_press")) pet_local_alarm_choose(PET_ALARM_OFF);
      if (!strcmp(event_name,"button.encoder.long_press"))
        copy_text(state->screen_page,sizeof(state->screen_page),"app");
    }
    state->last_update_ms = event->ts_ms;
    return;
  }
  if (state && !strcmp(state->screen_page,"app") && !strcmp(event_name,"button.encoder.long_press") &&
      (!binding || !strcmp(binding->action,"disabled")) && !pet_p4_state_approval_pending(state,event->ts_ms) &&
      pet_local_alarm_open()) {
    copy_text(state->screen_page,sizeof(state->screen_page),PET_ALARM_PAGE);
    state->last_update_ms = event->ts_ms;
    return;
  }
#endif
#if PET_P4_SYSTEM_WIFI
  if (pet_settings_active(state)) {
    if (!strcmp(event_name, "joystick.up"))
      pet_settings_input(state, PET_SETTINGS_UP, event->ts_ms);
    else if (!strcmp(event_name, "joystick.down"))
      pet_settings_input(state, PET_SETTINGS_DOWN, event->ts_ms);
    else if (!strcmp(event_name, "knob.rotate_ccw"))
      pet_settings_input(state, PET_SETTINGS_LEFT, event->ts_ms);
    else if (!strcmp(event_name, "knob.rotate_cw"))
      pet_settings_input(state, PET_SETTINGS_RIGHT, event->ts_ms);
    else if (!strcmp(event_name, "button.encoder.short_press") ||
             !strcmp(event_name, "button.sw1.short_press"))
      pet_settings_input(state, PET_SETTINGS_ENTER, event->ts_ms);
    else if (!strcmp(event_name, "button.sw3.short_press") ||
             !strcmp(event_name, "button.encoder.long_press"))
      pet_settings_input(state, PET_SETTINGS_BACK, event->ts_ms);
    return;
  }
  if (binding && !strcmp(binding->action, PET_SETTINGS_ACTION)) {
    // Keep device navigation local even if the current page cannot open Settings.
    (void)pet_settings_open(state, event->ts_ms);
    return;
  }
#endif
#if PET_P4_HAS_BLE
  if (state && state->ble_only_desktop && binding
      && (!strcmp(binding->action, "voice_ptt") || !strcmp(binding->action, "realtime_chat"))) {
    if (strcmp(gesture, "hold_end") != 0
        && (!strcmp(state->screen_page, "main") || !strcmp(binding->action, "realtime_chat"))) {
      pet_p4_renderer_voice_usb_notice(event->ts_ms);
    }
    send_ignored_component_event(state, send_line, ctx, event, event_name, gesture);
    return;
  }
#endif
  // Home Back can also cancel music while the desktop is preparing it.
  if (state && binding && strcmp(state->screen_page, "main") == 0
      && strcmp(binding->action, "page_back") == 0) {
    pet_p4_media_stop_background(send_line, ctx);
    state->last_update_ms = event->ts_ms;
    send_input_event(state, send_line, ctx, event, event_name, gesture, binding, "media_stop", true);
    return;
  }
  const pet_p4_input_binding_t *global_exit = active_global_priority_binding(state, event_name);
  if (state && !strcmp(state->screen_page, "touch_test")) {
    /* Diagnostic input is isolated; configured global Back/realtime wins. */
    if (binding && (!strcmp(binding->action, "page_back") || !strcmp(binding->action, "realtime_chat"))) {
      copy_text(state->screen_page, sizeof(state->screen_page), "main");
      state->touch_test.pointer_down = false;
      send_input_event(state, send_line, ctx, event, event_name, gesture, binding, "",
                       !strcmp(binding->action, "page_back"));
    } else if (!strcmp(event_name, "button.sw1.short_press")) {
      pet_p4_slice_start(&state->touch_test, event->ts_ms);
      state->touch_test_until_ms = event->ts_ms + 120000;
    } else send_ignored_component_event(state, send_line, ctx, event, event_name, gesture);
    return;
  }
  if (global_exit) {
    char miniapp_action[PET_P4_MINIAPP_ACTION_MAX] = {0};
    const bool handled_locally = apply_local_action(
      state,
      global_exit,
      event->ts_ms,
      miniapp_action,
      sizeof(miniapp_action)
    );
    send_input_event(
      state,
      send_line,
      ctx,
      event,
      event_name,
      gesture,
      global_exit,
      miniapp_action,
      handled_locally
    );
    return;
  }
  if (dispatch_component_binding_event(
        state,
        send_line,
        ctx,
        event,
        event_name,
        gesture
      )) return;
  // While a component is open, its package owns optional gameplay buttons.
  // An unmapped system-navigation gesture must not fall through to the global
  // action (for example SW2 -> component_center) and look like a second exit.
  // The configured page_back and realtime_chat gestures were handled above.
  if (state
      && strcmp(state->screen_page, "app") == 0
      && binding
      && component_system_action(binding->action)) {
    send_ignored_component_event(
      state,
      send_line,
      ctx,
      event,
      event_name,
      gesture
    );
    return;
  }
  char miniapp_action[PET_P4_MINIAPP_ACTION_MAX] = {0};
  bool handled_locally = apply_local_action(
    state,
    binding,
    event->ts_ms,
    miniapp_action,
    sizeof(miniapp_action)
  );
  if (binding && strcmp(binding->action, "voice_key_forward") == 0) {
    const bool physical_button = strncmp(event_name, "button.", 7) == 0;
    const bool tap = strcmp(gesture, "short_press") == 0 ||
      strcmp(gesture, "long_press") == 0 || strcmp(gesture, "double_press") == 0;
    handled_locally = state && strcmp(state->screen_page, "main") == 0 && physical_button && tap
      && pet_p4_native_voice_key_tap(binding->value);
  }
#if PET_P4_SYSTEM_WIFI
  if (state && binding && !handled_locally && !strcmp(binding->action, "voice_ptt") &&
      !strcmp(gesture, "hold_start") &&
      !pet_p4_state_usb_client_connected(state, (uint64_t)(esp_timer_get_time() / 1000))) {
    if (pet_p4_lan_voice_press(state, event->control, (uint64_t)(esp_timer_get_time() / 1000))) {
      state->session_voice_lan_button = event->control + 1u;
      state->session_voice_active = true;
    }
    return;
  }
#endif
  if (binding && strcmp(binding->action, "voice_ptt") == 0) {
    if (strcmp(gesture, "hold_end") == 0) {
      if (state) state->session_voice_active = false;
      handled_locally = pet_p4_audio_capture_stop() == ESP_OK;
    } else if (!handled_locally && strcmp(gesture, "hold_start") == 0) {
      uint64_t now = (uint64_t)esp_timer_get_time() / 1000;
      uint32_t token = 0;
      const bool was_blocked = state && state->voice_feedback.blocks_unscoped_confirm;
      if (state && !strcmp(state->screen_page, "main")
          && pet_p4_state_usb_client_connected(state, now))
        token = pet_voice_feedback_begin(&state->voice_feedback, now);
      handled_locally = pet_p4_audio_capture_start_button(state, token) == ESP_OK;
      if (state) {
        state->session_voice_active = handled_locally;
        if (token && !handled_locally) {
          pet_voice_feedback_clear(&state->voice_feedback);
          state->voice_feedback.blocks_unscoped_confirm = was_blocked;
        }
      }
    }
  }
  send_input_event(
    state,
    send_line,
    ctx,
    event,
    event_name,
    gesture,
    binding,
    miniapp_action,
    handled_locally
  );
}

#define DEVICE_DOUBLE_PRESS_MS 280u
typedef struct {
  pet_p4_input_event_t event;
  unsigned int config_epoch;
  uint64_t component_context;
  char page[PET_P4_PAGE_MAX];
  bool waiting;
  bool second_down;
} pending_button_click_t;

static pending_button_click_t g_pending_clicks[3];

static bool double_press_context_allowed(const pet_p4_runtime_state_t *state) {
  return state && !state->approval_active && !state->session_voice_active &&
    !pet_p4_conversation_active(state) &&
    (!strcmp(state->screen_page, "main") || !strcmp(state->screen_page, "app"));
}

static bool pending_click_current(const pending_button_click_t *click,
                                  const pet_p4_runtime_state_t *state) {
  return double_press_context_allowed(state) &&
    click->config_epoch == g_input_config_epoch &&
    !strcmp(click->page, state->screen_page) &&
    (strcmp(click->page, "app") ||
      click->component_context == pet_p4_miniapp_input_context());
}

static void finish_pending_clicks(pet_p4_runtime_state_t *state, pet_p4_send_line_fn send_line,
                                  void *ctx, unsigned long long now) {
  for (unsigned i = 0; i < 3; ++i) {
    pending_button_click_t *click = &g_pending_clicks[i];
    if (!click->waiting) continue;
    if (!pending_click_current(click, state)) {
      click->waiting = false;
    } else if (!click->second_down && now >= click->event.ts_ms + DEVICE_DOUBLE_PRESS_MS) {
      char event_name[PET_P4_INPUT_EVENT_MAX];
      snprintf(event_name, sizeof(event_name), "%s.short_press", button_event_prefix(click->event.control));
      click->waiting = false;
      /* A deferred click must still predate any draft displayed after the press. */
      if (state->voice_feedback.phase != PET_VOICE_DRAFT) click->event.ts_ms = now;
      dispatch_binding_event(state, send_line, ctx, &click->event, event_name, "short_press");
    }
  }
}

static bool defer_device_click(pet_p4_runtime_state_t *state, pet_p4_send_line_fn send_line,
                               void *ctx, const pet_p4_input_event_t *event, const char *short_event) {
  if (event->control > PET_P4_INPUT_CONTROL_SW3 || !double_press_context_allowed(state)) return false;
  char double_event[PET_P4_INPUT_EVENT_MAX];
  snprintf(double_event, sizeof(double_event), "%s.double_press", button_event_prefix(event->control));
  const pet_p4_input_binding_t *binding = active_binding(double_event);
  const bool in_app = !strcmp(state->screen_page, "app");
  if (in_app) {
    if (active_global_priority_binding(state, short_event) ||
        (!active_global_priority_binding(state, double_event) &&
         !pet_p4_miniapp_has_input(double_event))) return false;
  } else if (!binding || !strcmp(binding->action, "disabled")) {
    return false;
  }
  pending_button_click_t *click = &g_pending_clicks[event->control];
  if (click->waiting && pending_click_current(click, state)) {
    click->waiting = false;
    dispatch_binding_event(state, send_line, ctx, event, double_event, "double_press");
    return true;
  }
  click->event = *event;
  click->config_epoch = g_input_config_epoch;
  click->component_context = in_app ? pet_p4_miniapp_input_context() : 0;
  copy_text(click->page, sizeof(click->page), state->screen_page);
  click->waiting = true;
  click->second_down = false;
  return true;
}

static void process_button_event(
  pet_p4_runtime_state_t *state,
  pet_p4_send_line_fn send_line,
  void *ctx,
  const pet_p4_input_event_t *event
) {
  char event_name[PET_P4_INPUT_EVENT_MAX];
  const char *prefix = button_event_prefix(event->control);
  if (!prefix[0]) return;
  static bool early_sw1=false;
  static bool held_sw1=false;
  if(event->gesture==PET_P4_INPUT_GESTURE_DOWN){
    if(event->control!=PET_P4_INPUT_CONTROL_SW1)return;
    early_sw1=false;
    held_sw1=false;
    snprintf(event_name,sizeof(event_name),"%s.short_press",prefix);
    char long_name[PET_P4_INPUT_EVENT_MAX],hold_name[PET_P4_INPUT_EVENT_MAX];
    snprintf(long_name,sizeof(long_name),"%s.long_press",prefix);
    snprintf(hold_name,sizeof(hold_name),"%s.hold",prefix);
    const pet_p4_input_binding_t *hold=active_binding(hold_name);
    const bool component_hold=pet_p4_miniapp_hold_input(event_name);
    /* A declared hold owns the whole depression inside its component. Legacy
     * PTT remains the fallback on the pet page, not a blocker for charge/release.
     * Explicit global navigation/realtime and other hold bindings still win. */
    const bool hold_reserved=hold&&strcmp(hold->action,"disabled")
      &&!(component_hold&&!strcmp(hold->action,"voice_ptt"));
    if(state&&!pet_p4_conversation_active(state)&&!strcmp(state->screen_page,"app")
       &&(pet_p4_miniapp_input_policy(event_name,true)||component_hold)
       &&!active_global_priority_binding(state,event_name)
       &&!active_global_priority_binding(state,long_name)
       &&!hold_reserved){
      early_sw1=true;
      if(component_hold){
        char action[48];
        if(pet_p4_miniapp_resolve_input(event_name,action,sizeof(action)))
          held_sw1=pet_p4_miniapp_hold_event(action,0,1,event->ts_ms);
      }
      else dispatch_binding_event(state,send_line,ctx,event,event_name,"press");
    }
    return;
  }
  if(event->control==PET_P4_INPUT_CONTROL_SW1&&early_sw1){
    if(event->gesture==PET_P4_INPUT_GESTURE_UP){
      if(held_sw1)pet_p4_miniapp_hold_event(NULL,state&&!pet_p4_conversation_active(state)&&!strcmp(state->screen_page,"app")?1:2,1,event->ts_ms);
      early_sw1=false;held_sw1=false;
    }
    /* A single physical depression produces exactly one strike/flap. */
    return;
  }

  if (event->gesture == PET_P4_INPUT_GESTURE_HOLD_START
      || event->gesture == PET_P4_INPUT_GESTURE_HOLD_END) {
    char long_event_name[PET_P4_INPUT_EVENT_MAX];
    snprintf(long_event_name, sizeof(long_event_name), "%s.long_press", prefix);
    if (state && !pet_p4_conversation_active(state)
        && strcmp(state->screen_page, "app") == 0
        && pet_p4_miniapp_has_input(long_event_name)) {
      return;
    }
    snprintf(event_name, sizeof(event_name), "%s.hold", prefix);
    const pet_p4_input_binding_t *binding = active_binding(event_name);
    if (binding && strcmp(binding->action, "disabled") != 0) {
      dispatch_binding_event(
        state,
        send_line,
        ctx,
        event,
        event_name,
        event->gesture == PET_P4_INPUT_GESTURE_HOLD_START ? "hold_start" : "hold_end"
      );
    }
    return;
  }
  if (event->gesture == PET_P4_INPUT_GESTURE_SHORT_PRESS) {
    snprintf(event_name, sizeof(event_name), "%s.short_press", prefix);
    if (!defer_device_click(state, send_line, ctx, event, event_name))
      dispatch_binding_event(state, send_line, ctx, event, event_name, "short_press");
  } else if (event->gesture == PET_P4_INPUT_GESTURE_LONG_PRESS) {
    snprintf(event_name, sizeof(event_name), "%s.long_press", prefix);
    const pet_p4_input_binding_t *binding = active_binding(event_name);
    if (event->control == PET_P4_INPUT_CONTROL_ENCODER && state
        && !strcmp(state->screen_page, "components") && !pet_p4_conversation_active(state)
        && (!binding || !strcmp(binding->action, "disabled"))) {
      pet_center_filter_t filter = (pet_p4_miniapp_center_filter() + 1) % PET_CENTER_FILTER_COUNT;
      if (pet_p4_miniapp_center_set_filter(filter)) state->last_update_ms = event->ts_ms;
      return;
    }
    dispatch_binding_event(state, send_line, ctx, event, event_name, "long_press");
  }
}

#if PET_P4_SYSTEM_WIFI
#define BLE_DOUBLE_MS 280u
static struct {
  unsigned down;
  unsigned ignore;
  unsigned normal_down;
  bool active;
  bool stick_neutral;
  uint32_t deadline[3];
} keyboard_gestures = { .stick_neutral = true };

static void keyboard_tick(uint32_t now) {
  for (unsigned button = 0; button < 3; ++button) {
    const uint32_t deadline = keyboard_gestures.deadline[button];
    if (deadline && (int32_t)(now - deadline) > 0) {
      keyboard_gestures.deadline[button] = 0;
      (void)pet_ble_keyboard_send(pet_ble_keyboard_chord(button * 3));
    }
  }
}

static void keyboard_click(unsigned button, uint32_t now) {
  const unsigned slot = button * 3;
  if (button >= 3) {
    (void)pet_ble_keyboard_send(pet_ble_keyboard_chord(slot));
    return;
  }
  if (keyboard_gestures.deadline[button]) {
    keyboard_gestures.deadline[button] = 0;
    (void)pet_ble_keyboard_send(pet_ble_keyboard_chord(slot + 1));
  } else if (pet_ble_keyboard_chord(slot + 1)) {
    keyboard_gestures.deadline[button] = (now + BLE_DOUBLE_MS) | 1u;
  } else {
    (void)pet_ble_keyboard_send(pet_ble_keyboard_chord(slot));
  }
}

static bool keyboard_input(const pet_p4_input_event_t *event) {
  const bool active = keyboard_gestures.active;
  const uint32_t now = (uint32_t)event->ts_ms;
  if (active) keyboard_tick(now);
  if (event->control <= PET_P4_INPUT_CONTROL_ENCODER_PRESS) {
    const unsigned button = (unsigned)event->control, bit = 1u << button;
    if (event->gesture == PET_P4_INPUT_GESTURE_DOWN) {
      keyboard_gestures.down |= bit;
      if (!active) keyboard_gestures.normal_down |= bit;
    }
    if (keyboard_gestures.ignore & bit) {
      const bool release = event->gesture == PET_P4_INPUT_GESTURE_UP ||
                           event->gesture == PET_P4_INPUT_GESTURE_HOLD_END;
      const bool normal_owns = (keyboard_gestures.normal_down & bit) != 0;
      if (event->gesture == PET_P4_INPUT_GESTURE_UP) {
        keyboard_gestures.down &= ~bit;
        keyboard_gestures.ignore &= ~bit;
        keyboard_gestures.normal_down &= ~bit;
      }
      /* Normal mode owns the release if it received the original down. */
      return !release || !normal_owns;
    }
    if (event->gesture == PET_P4_INPUT_GESTURE_UP) {
      keyboard_gestures.down &= ~bit;
      keyboard_gestures.normal_down &= ~bit;
    }
    if (active && event->gesture == PET_P4_INPUT_GESTURE_SHORT_PRESS) keyboard_click(button, now);
    if (active && event->gesture == PET_P4_INPUT_GESTURE_LONG_PRESS)
      (void)pet_ble_keyboard_send(pet_ble_keyboard_chord(button * 3 + 2));
  } else if (event->control == PET_P4_INPUT_CONTROL_JOYSTICK &&
             event->gesture == PET_P4_INPUT_GESTURE_DIRECTION) {
    if (event->delta == PET_P4_JOYSTICK_CENTER) keyboard_gestures.stick_neutral = true;
    else if (keyboard_gestures.stick_neutral) {
      keyboard_gestures.stick_neutral = false;
      if (active && event->delta >= PET_P4_JOYSTICK_UP && event->delta <= PET_P4_JOYSTICK_RIGHT)
        (void)pet_ble_keyboard_send(
          pet_ble_keyboard_chord(12 + 2 * (unsigned)(event->delta - PET_P4_JOYSTICK_UP)));
    }
  }
  return active;
}

static void keyboard_context(const pet_p4_runtime_state_t *state, bool connected) {
  const bool keyboard_active = connected && state && !state->approval_active && !pet_settings_active(state);
  if (keyboard_gestures.active != keyboard_active) {
    keyboard_gestures.active = keyboard_active;
    keyboard_gestures.ignore = keyboard_gestures.down;
    memset(keyboard_gestures.deadline, 0, sizeof(keyboard_gestures.deadline));
    memset(g_pending_clicks, 0, sizeof(g_pending_clicks));
    pet_p4_miniapp_side_axis(0);
  }
}

#endif

void pet_p4_input_process(
  pet_p4_runtime_state_t *state,
  pet_p4_send_line_fn send_line,
  void *ctx
) {
  pet_p4_input_event_t event;
  if (!g_event_queue) return;
#if PET_P4_SYSTEM_WIFI
  const bool keyboard_connected = pet_ble_keyboard_connected();
#endif
  static unsigned envelope_press;
  while (xQueueReceive(g_event_queue, &event, 0) == pdTRUE) {
    pet_p4_miniapp_hardware_guard(state && !strcmp(state->screen_page, "app")
      && !state->approval_active && !pet_p4_conversation_active(state)
      && !state->asset_transfer_active && !pet_p4_ota_transfer_active());
    /* Preserve cancellation across several queued navigation events in one
     * loop, including leave-and-return before the worker finishes loading. */
    pet_p4_miniapp_activation_guard(state && !strcmp(state->screen_page, "components")
      && !pet_p4_conversation_active(state));
#if PET_P4_SYSTEM_WIFI
    keyboard_context(state, keyboard_connected);
    /* SW3 long remains a local escape if unassigned in HID mode. Holding the
     * knob while long-pressing SW3 also works with a custom SW3 chord. */
    if (keyboard_gestures.active && event.control == PET_P4_INPUT_CONTROL_SW3 &&
        event.gesture == PET_P4_INPUT_GESTURE_LONG_PRESS &&
        (!pet_ble_keyboard_chord(8) || (keyboard_gestures.down & (1u << PET_P4_INPUT_CONTROL_ENCODER_PRESS))) &&
        pet_settings_open(state,event.ts_ms)) continue;
    const bool keyboard_owns = keyboard_input(&event);
    if (state && state->session_voice_lan_button == event.control + 1u &&
        (event.gesture == PET_P4_INPUT_GESTURE_HOLD_END || event.gesture == PET_P4_INPUT_GESTURE_UP)) {
      if (state->approval_active || keyboard_owns) pet_p4_lan_voice_cancel();
      state->session_voice_lan_button = 0;
      state->session_voice_active = false;
      continue;
    }
    if (keyboard_owns) { envelope_press=0; continue; }
#endif
    /* The pending DSH approval owns every physical event while it is visible. */
    if (handle_approval_input(state, send_line, ctx, &event)) {
      envelope_press=0;
      memset(g_pending_clicks, 0, sizeof(g_pending_clicks));
      continue;
    }
    if (event.control == PET_P4_INPUT_CONTROL_SW1) {
      const unsigned visible = pet_p4_envelope_allowed(state,event.ts_ms) &&
          pet_component_card_visible(&state->component_card,event.ts_ms) ? state->component_card.reply_ticket : 0;
      if (event.gesture == PET_P4_INPUT_GESTURE_DOWN) {
        envelope_press=visible;
        if (envelope_press) {
          memset(&g_pending_clicks[event.control],0,sizeof g_pending_clicks[event.control]);
          continue;
        }
      } else if (event.gesture == PET_P4_INPUT_GESTURE_SHORT_PRESS && envelope_press) {
        if (visible == envelope_press && pet_net_device_quick_reply(visible)) {
          state->component_card.until_ms=0;
          state->last_update_ms=event.ts_ms;
        }
        envelope_press=0;
        continue;
      } else if (event.gesture == PET_P4_INPUT_GESTURE_HOLD_START ||
                 event.gesture == PET_P4_INPUT_GESTURE_LONG_PRESS || event.gesture == PET_P4_INPUT_GESTURE_UP) {
        envelope_press=0;
      }
    }
    if (event.control == PET_P4_INPUT_CONTROL_SW1 &&
        !active_global_priority_binding(state, "button.sw1.short_press") &&
        !active_global_priority_binding(state, "button.sw1.double_press") &&
        pet_p4_miniapp_hardware_key(event.gesture == PET_P4_INPUT_GESTURE_DOWN,
                                    event.gesture == PET_P4_INPUT_GESTURE_SHORT_PRESS, event.ts_ms)) {
      if (event.gesture == PET_P4_INPUT_GESTURE_SHORT_PRESS) {
        g_pending_clicks[event.control].waiting = false;
        continue;
      }
    }
    if (event.control <= PET_P4_INPUT_CONTROL_SW3) {
      pending_button_click_t *click = &g_pending_clicks[event.control];
      if (event.gesture == PET_P4_INPUT_GESTURE_LONG_PRESS ||
          event.gesture == PET_P4_INPUT_GESTURE_HOLD_START) {
        click->waiting = false;
      } else if (event.gesture == PET_P4_INPUT_GESTURE_SHORT_PRESS) {
        click->second_down = false;
      }
    }
    finish_pending_clicks(state, send_line, ctx, event.ts_ms);
    if (event.control <= PET_P4_INPUT_CONTROL_SW3 && event.gesture == PET_P4_INPUT_GESTURE_DOWN) {
      g_pending_clicks[event.control].second_down = true;
    }
    if (event.control == PET_P4_INPUT_CONTROL_JOYSTICK
        && (event.gesture == PET_P4_INPUT_GESTURE_DIRECTION||event.gesture==PET_P4_INPUT_GESTURE_REPEAT)) {
      static pet_p4_input_gate_t gate;
      unsigned page=state&&pet_p4_conversation_active(state)?4:state&&!strcmp(state->screen_page,"app")?0:state&&!strcmp(state->screen_page,"main")?1:state&&!strcmp(state->screen_page,"components")?2:3;
      uint64_t context=pet_p4_miniapp_input_context()|((uint64_t)page<<60);
      bool repeated=event.gesture==PET_P4_INPUT_GESTURE_REPEAT;
      /* A context change requires actual neutral, not merely another direction. */
      if(!pet_p4_input_gate_accept(&gate,event.delta==PET_P4_JOYSTICK_CENTER,context)){pet_p4_miniapp_side_axis(0);continue;}
      const char *event_name = "";
      const char *gesture = "";
      switch ((pet_p4_joystick_direction_t) event.delta) {
        case PET_P4_JOYSTICK_UP:
          event_name = "joystick.up";
          gesture = "up";
          event.delta = 0;
          break;
        case PET_P4_JOYSTICK_DOWN:
          event_name = "joystick.down";
          gesture = "down";
          event.delta = 0;
          break;
        case PET_P4_JOYSTICK_LEFT:
          event_name = "knob.rotate_ccw";
          gesture = "left";
          event.delta = -1;
          break;
        case PET_P4_JOYSTICK_RIGHT:
          event_name = "knob.rotate_cw";
          gesture = "right";
          event.delta = 1;
          break;
        default:
          break;
      }
      bool side_input=state&&!pet_p4_conversation_active(state)&&!strcmp(state->screen_page,"app");
      int side_direction=!strcmp(event_name,"knob.rotate_ccw")?-1:!strcmp(event_name,"knob.rotate_cw")?1:0;
      if(side_input)pet_p4_miniapp_side_axis(event_name[0]&&active_global_priority_binding(state,event_name)?0:side_direction);
      if (!event_name[0]) continue;
#if PET_BLE_ACCESSORY
      if (side_input && !repeated && !active_global_priority_binding(state,event_name) &&
          pet_accessory_edit(side_direction ? side_direction : !strcmp(gesture,"up") ? 1 : -1,
                             side_direction!=0,event.ts_ms)) continue;
#endif
      if(repeated&&state&&!strcmp(state->screen_page,"app")&&
         (!pet_p4_miniapp_input_policy(event_name,false)||active_global_priority_binding(state,event_name)))continue;
      if (state && !pet_p4_conversation_active(state)
          && strcmp(state->screen_page, "app") == 0
          && !pet_p4_miniapp_has_input(event_name)
          && !active_global_priority_binding(state, event_name)) {
        send_ignored_component_event(
          state,
          send_line,
          ctx,
          &event,
          event_name,
          gesture
        );
        continue;
      }
      dispatch_binding_event(state, send_line, ctx, &event, event_name, gesture);
    } else if (event.control == PET_P4_INPUT_CONTROL_ENCODER
        && event.gesture == PET_P4_INPUT_GESTURE_ROTATE) {
      const char *event_name = event.delta > 0 ? "knob.rotate_cw" : "knob.rotate_ccw";
      if (state && !pet_p4_conversation_active(state) && strcmp(state->screen_page, "components") == 0
          && !active_global_priority_binding(state, event_name)) {
        static const pet_p4_input_binding_t select_binding = {
          .event = "knob.rotate_cw",
          .action = "component_select",
          .value = "",
        };
        (void) pet_p4_miniapp_catalog_move(event.delta);
        state->last_update_ms = event.ts_ms;
        send_input_event(
          state,
          send_line,
          ctx,
          &event,
          event_name,
          event.delta > 0 ? "rotate_cw" : "rotate_ccw",
          &select_binding,
          "component_select",
          true
        );
        continue;
      }
      if (state && !pet_p4_conversation_active(state)
          && strcmp(state->screen_page, "app") == 0
          && !pet_p4_miniapp_has_input(event_name)
          && !active_global_priority_binding(state, event_name)) {
        send_ignored_component_event(
          state,
          send_line,
          ctx,
          &event,
          event_name,
          event.delta > 0 ? "rotate_cw" : "rotate_ccw"
        );
        continue;
      }
      dispatch_binding_event(
        state,
        send_line,
        ctx,
        &event,
        event_name,
        event.delta > 0 ? "rotate_cw" : "rotate_ccw"
      );
    } else {
      process_button_event(state, send_line, ctx, &event);
    }
  }
#if PET_P4_SYSTEM_WIFI
  keyboard_context(state, keyboard_connected);
  if (keyboard_gestures.active) keyboard_tick((uint32_t)(esp_timer_get_time() / 1000ULL));
#endif
  finish_pending_clicks(state, send_line, ctx, esp_timer_get_time() / 1000ULL);
  pet_p4_miniapp_activation_guard(state && !strcmp(state->screen_page, "components")
    && !pet_p4_conversation_active(state));
}

unsigned int pet_p4_input_dropped_events(void) {
  return atomic_load_explicit(&g_dropped_events, memory_order_relaxed);
}

void pet_p4_input_get_joystick_snapshot(pet_p4_input_joystick_snapshot_t *snapshot) {
  if (!snapshot) return;
  if(pet_observation_capture(&g_joystick_observation,snapshot,sizeof(*snapshot))!=PET_OBSERVATION_OK)
    *snapshot=(pet_p4_input_joystick_snapshot_t){0};
}
