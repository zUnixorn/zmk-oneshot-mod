/*
 * Copyright (c) 2020 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_behavior_oneshot_mod

#include <zephyr/device.h>
#include <drivers/behavior.h>
#include <zephyr/logging/log.h>
#include <zmk/behavior.h>

#include <zmk/matrix.h>
#include <zmk/endpoints.h>
#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/events/keycode_state_changed.h>
#include <zmk/events/modifiers_state_changed.h>
#include <zmk/hid.h>
#include <zmk/keymap.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

#define KEY_PRESS DEVICE_DT_NAME(DT_INST(0, zmk_behavior_key_press))

#define ZMK_BHV_ONESHOT_MOD_MAX_HELD CONFIG_ZMK_BEHAVIOR_ONESHOT_MOD_MAX_HELD

#define ZMK_BHV_ONESHOT_MOD_POSITION_FREE UINT32_MAX

struct behavior_oneshot_mod_config {
    uint32_t release_after_ms;
    bool quick_release;
    bool lazy;
    bool ignore_modifiers;
    struct zmk_behavior_binding behavior;
};

struct active_oneshot_mod {
    uint32_t position;
#if IS_ENABLED(CONFIG_ZMK_SPLIT)
    uint8_t source;
#endif
    uint32_t param1;
    const struct behavior_oneshot_mod_config *config;
    // timer data.
    bool timer_started;
    bool timer_cancelled;
    int64_t release_at;
    struct k_work_delayable release_timer;
    // usage page and keycode for the key that is being modified by this oneshot mod
    uint8_t modified_key_usage_page;
    uint32_t modified_key_keycode;
};

struct active_oneshot_mod active_oneshot_mods[ZMK_BHV_ONESHOT_MOD_MAX_HELD] = {};

static struct active_oneshot_mod *store_oneshot_mod(struct zmk_behavior_binding_event *event,
                                                  uint32_t param1,
                                                  const struct behavior_oneshot_mod_config *config) {
    for (int i = 0; i < ZMK_BHV_ONESHOT_MOD_MAX_HELD; i++) {
        struct active_oneshot_mod *const oneshot_mod = &active_oneshot_mods[i];
        if (oneshot_mod->position != ZMK_BHV_ONESHOT_MOD_POSITION_FREE ||
            oneshot_mod->timer_cancelled) {
            continue;
        }
        oneshot_mod->position = event->position;
#if IS_ENABLED(CONFIG_ZMK_SPLIT)
        oneshot_mod->source = event->source;
#endif
        oneshot_mod->param1 = param1;
        oneshot_mod->config = config;
        oneshot_mod->release_at = 0;
        oneshot_mod->timer_cancelled = false;
        oneshot_mod->timer_started = false;
        oneshot_mod->modified_key_usage_page = 0;
        oneshot_mod->modified_key_keycode = 0;
        return oneshot_mod;
    }
    return NULL;
}

static void clear_oneshot_mod(struct active_oneshot_mod *oneshot_mod) {
    LOG_DBG("clearing oneshot mod at position %d, param %d", oneshot_mod->position,
            oneshot_mod->param1);
    oneshot_mod->position = ZMK_BHV_ONESHOT_MOD_POSITION_FREE;
}

static struct active_oneshot_mod *
find_oneshot_mod(uint32_t position, struct zmk_behavior_binding behavior, uint32_t binding_param) {
    for (int i = 0; i < ZMK_BHV_ONESHOT_MOD_MAX_HELD; i++) {
        if (active_oneshot_mods[i].position == position &&
            active_oneshot_mods[i].config->behavior.behavior_dev == behavior.behavior_dev &&
            active_oneshot_mods[i].param1 == binding_param &&
            !active_oneshot_mods[i].timer_cancelled) {
            return &active_oneshot_mods[i];
        }
    }
    return NULL;
}

static inline int press_oneshot_mod_behavior(struct active_oneshot_mod *oneshot_mod,
                                            int64_t timestamp) {
    struct zmk_behavior_binding binding = {
        .behavior_dev = oneshot_mod->config->behavior.behavior_dev,
        .param1 = oneshot_mod->param1,
    };
    struct zmk_behavior_binding_event event = {
        .position = oneshot_mod->position,
        .timestamp = timestamp,
#if IS_ENABLED(CONFIG_ZMK_SPLIT)
        .source = oneshot_mod->source,
#endif
    };
    return zmk_behavior_invoke_binding(&binding, event, true);
}

static inline int release_oneshot_mod_behavior(struct active_oneshot_mod *oneshot_mod,
                                              int64_t timestamp) {
    struct zmk_behavior_binding binding = {
        .behavior_dev = oneshot_mod->config->behavior.behavior_dev,
        .param1 = oneshot_mod->param1,
    };
    struct zmk_behavior_binding_event event = {
        .position = oneshot_mod->position,
        .timestamp = timestamp,
#if IS_ENABLED(CONFIG_ZMK_SPLIT)
        .source = oneshot_mod->source,
#endif
    };

    clear_oneshot_mod(oneshot_mod);
    return zmk_behavior_invoke_binding(&binding, event, false);
}

static inline void on_oneshot_mod_timeout(struct active_oneshot_mod *oneshot_mod) {
    // If the key is lazy, a release is not needed on timeout
    if (oneshot_mod->config->lazy) {
        clear_oneshot_mod(oneshot_mod);
    } else {
        release_oneshot_mod_behavior(oneshot_mod, oneshot_mod->release_at);
    }
}

static int stop_timer(struct active_oneshot_mod *oneshot_mod) {
    int timer_cancel_result = k_work_cancel_delayable(&oneshot_mod->release_timer);
    if (timer_cancel_result == -EINPROGRESS) {
        // too late to cancel, we'll let the timer handler clear up.
        oneshot_mod->timer_cancelled = true;
    }
    return timer_cancel_result;
}

static int on_oneshot_mod_binding_pressed(struct zmk_behavior_binding *binding,
                                         struct zmk_behavior_binding_event event) {
    const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
    const struct behavior_oneshot_mod_config *cfg = dev->config;
    struct active_oneshot_mod *oneshot_mod;
    oneshot_mod = find_oneshot_mod(event.position, cfg->behavior, binding->param1);
    if (oneshot_mod != NULL) {
        LOG_DBG("found same oneshot mod pressed at position %d, release it first", event.position);
        stop_timer(oneshot_mod);
        release_oneshot_mod_behavior(oneshot_mod, event.timestamp);
    }
    oneshot_mod = store_oneshot_mod(&event, binding->param1, cfg);
    if (oneshot_mod == NULL) {
        LOG_ERR("unable to store oneshot mod, did you press more than %d oneshot_mod?",
                ZMK_BHV_ONESHOT_MOD_MAX_HELD);
        return ZMK_BEHAVIOR_OPAQUE;
    }

    LOG_DBG("%d new oneshot_mod", event.position);
    if (!oneshot_mod->config->lazy) {
        // press the key now if it's not lazy
        press_oneshot_mod_behavior(oneshot_mod, event.timestamp);
    }
    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_oneshot_mod_binding_released(struct zmk_behavior_binding *binding,
                                          struct zmk_behavior_binding_event event) {
    const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
    const struct behavior_oneshot_mod_config *cfg = dev->config;
    struct active_oneshot_mod *oneshot_mod =
        find_oneshot_mod(event.position, cfg->behavior, binding->param1);
    if (oneshot_mod == NULL) {
        LOG_ERR("ACTIVE ONESHOT MOD CLEARED TOO EARLY");
        return ZMK_BEHAVIOR_OPAQUE;
    }

    if (oneshot_mod->modified_key_usage_page != 0 && oneshot_mod->modified_key_keycode != 0) {
        LOG_DBG("Another key was pressed while the oneshot mod was pressed. Act like a normal key.");
        return release_oneshot_mod_behavior(oneshot_mod, event.timestamp);
    }

    // No other key was pressed. Start the timer.
    oneshot_mod->timer_started = true;
    oneshot_mod->release_at = event.timestamp + oneshot_mod->config->release_after_ms;
    // adjust timer in case this behavior was queued by a hold-tap
    int32_t ms_left = oneshot_mod->release_at - k_uptime_get();
    if (ms_left > 0) {
        k_work_schedule(&oneshot_mod->release_timer, K_MSEC(ms_left));
    }
    return ZMK_BEHAVIOR_OPAQUE;
}

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)

static int oneshot_mod_parameter_domains(const struct device *sk,
                                        struct behavior_parameter_metadata *param_metadata) {
    const struct behavior_oneshot_mod_config *cfg = sk->config;

    struct behavior_parameter_metadata child_metadata;

    int err = behavior_get_parameter_metadata(zmk_behavior_get_binding(cfg->behavior.behavior_dev),
                                              &child_metadata);
    if (err < 0) {
        LOG_WRN("Failed to get the oneshot mod bound behavior parameter: %d", err);
        return err;
    }

    for (int s = 0; s < child_metadata.sets_len; s++) {
        const struct behavior_parameter_metadata_set *set = &child_metadata.sets[s];

        if (set->param2_values_len > 0) {
            return -ENOTSUP;
        }
    }

    *param_metadata = child_metadata;

    return 0;
}

#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)

static const struct behavior_driver_api behavior_oneshot_mod_driver_api = {
    .binding_pressed = on_oneshot_mod_binding_pressed,
    .binding_released = on_oneshot_mod_binding_released,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .get_parameter_metadata = oneshot_mod_parameter_domains,
#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
};

static int oneshot_mod_keycode_state_changed_listener(const zmk_event_t *eh);

ZMK_LISTENER(behavior_oneshot_mod, oneshot_mod_keycode_state_changed_listener);
ZMK_SUBSCRIPTION(behavior_oneshot_mod, zmk_keycode_state_changed);

static int oneshot_mod_keycode_state_changed_listener(const zmk_event_t *eh) {
    struct zmk_keycode_state_changed *ev = as_zmk_keycode_state_changed(eh);
    if (ev == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    // we want to make sure every oneshot mod is given a chance to lazy press their behavior before
    // the event gets reraised, and release their behavior after the event is reraised, so we keep
    // track of them. this allows us to ensure the oneshot mod is pressed and released "around" the
    // other key, especially in the case of lazy keys.
    struct active_oneshot_mod *oneshot_mods_to_press_before_reraise[ZMK_BHV_ONESHOT_MOD_MAX_HELD];
    struct active_oneshot_mod *oneshot_mods_to_release_after_reraise[ZMK_BHV_ONESHOT_MOD_MAX_HELD];

    // reraising the event frees it, so make a copy of any event data we might
    // need after it's been freed.
    const struct zmk_keycode_state_changed ev_copy = *ev;

    for (int i = 0; i < ZMK_BHV_ONESHOT_MOD_MAX_HELD; i++) {
        oneshot_mods_to_press_before_reraise[i] = NULL;
        oneshot_mods_to_release_after_reraise[i] = NULL;

        struct active_oneshot_mod *oneshot_mod = &active_oneshot_mods[i];
        if (oneshot_mod->position == ZMK_BHV_ONESHOT_MOD_POSITION_FREE) {
            continue;
        }

        if (strcmp(oneshot_mod->config->behavior.behavior_dev, KEY_PRESS) == 0 &&
            ZMK_HID_USAGE_ID(oneshot_mod->param1) == ev_copy.keycode &&
            ZMK_HID_USAGE_PAGE(oneshot_mod->param1) == ev_copy.usage_page &&
            SELECT_MODS(oneshot_mod->param1) == ev_copy.implicit_modifiers) {
            // don't catch key down events generated by the oneshot mod behavior itself
            continue;
        }

        if (ev_copy.state) { // key down
            if (oneshot_mod->config->ignore_modifiers &&
                is_mod(ev_copy.usage_page, ev_copy.keycode)) {
                // ignore modifier key press so we can stack oneshot mods and combine with other
                // modifiers
                continue;
            }
            if (oneshot_mod->modified_key_usage_page != 0 || oneshot_mod->modified_key_keycode != 0) {
                // this oneshot mod is already in use for a keycode
                continue;
            }

            // we don't want the timer to release the oneshot mod before the other key is released
            stop_timer(oneshot_mod);

            // If this event was queued, the timer may be triggered late or not at all.
            // Release the oneshot mod if the timer should've run out in the meantime.
            if (oneshot_mod->release_at != 0 && ev_copy.timestamp > oneshot_mod->release_at) {
                on_oneshot_mod_timeout(oneshot_mod);
                continue;
            }

            if (oneshot_mod->config->lazy) {
                // if the oneshot mod is lazy, we need to press it before the event is reraised
                oneshot_mods_to_press_before_reraise[i] = oneshot_mod;
            }
            if (oneshot_mod->timer_started) {
                if (oneshot_mod->config->quick_release) {
                    // immediately release the oneshot mod after the key press is handled.
                    oneshot_mods_to_release_after_reraise[i] = oneshot_mod;
                }
            }
            oneshot_mod->modified_key_usage_page = ev_copy.usage_page;
            oneshot_mod->modified_key_keycode = ev_copy.keycode;
        } else { // key up
            if (oneshot_mod->timer_started &&
                oneshot_mod->modified_key_usage_page == ev_copy.usage_page &&
                oneshot_mod->modified_key_keycode == ev_copy.keycode) {
                stop_timer(oneshot_mod);
                oneshot_mods_to_release_after_reraise[i] = oneshot_mod;
            }
        }
    }

    // give each oneshot mod a chance to press their behavior before the event is reraised
    for (int i = 0; i < ZMK_BHV_ONESHOT_MOD_MAX_HELD; i++) {
        struct active_oneshot_mod *oneshot_mod = oneshot_mods_to_press_before_reraise[i];
        if (!oneshot_mod) {
            continue;
        }

        press_oneshot_mod_behavior(oneshot_mod, ev_copy.timestamp);
    }
    // give each oneshot mod a chance to release their behavior after the event is reraised, lazily
    // reraising. keep track whether the event has been reraised so we only reraise it once
    bool event_reraised = false;
    for (int i = 0; i < ZMK_BHV_ONESHOT_MOD_MAX_HELD; i++) {
        struct active_oneshot_mod *oneshot_mod = oneshot_mods_to_release_after_reraise[i];
        if (!oneshot_mod) {
            continue;
        }

        if (!event_reraised) {
            struct zmk_keycode_state_changed_event dupe_ev =
                copy_raised_zmk_keycode_state_changed(ev);
            ZMK_EVENT_RAISE_AFTER(dupe_ev, behavior_oneshot_mod);
            event_reraised = true;
        }
        release_oneshot_mod_behavior(oneshot_mod, ev_copy.timestamp);
    }

    return event_reraised ? ZMK_EV_EVENT_CAPTURED : ZMK_EV_EVENT_BUBBLE;
}

void behavior_oneshot_mod_timer_handler(struct k_work *item) {
    struct k_work_delayable *d_work = k_work_delayable_from_work(item);
    struct active_oneshot_mod *oneshot_mod =
        CONTAINER_OF(d_work, struct active_oneshot_mod, release_timer);
    if (oneshot_mod->position == ZMK_BHV_ONESHOT_MOD_POSITION_FREE) {
        return;
    }
    if (oneshot_mod->timer_cancelled) {
        oneshot_mod->timer_cancelled = false;
    } else {
        on_oneshot_mod_timeout(oneshot_mod);
    }
}

static int behavior_oneshot_mod_init(const struct device *dev) {
    static bool init_first_run = true;
    if (init_first_run) {
        for (int i = 0; i < ZMK_BHV_ONESHOT_MOD_MAX_HELD; i++) {
            k_work_init_delayable(&active_oneshot_mods[i].release_timer,
                                  behavior_oneshot_mod_timer_handler);
            active_oneshot_mods[i].position = ZMK_BHV_ONESHOT_MOD_POSITION_FREE;
        }
    }
    init_first_run = false;
    return 0;
}

#define KP_INST(n)                                                                                 \
    static const struct behavior_oneshot_mod_config behavior_oneshot_mod_config_##n = {              \
        .behavior = ZMK_KEYMAP_EXTRACT_BINDING(0, DT_DRV_INST(n)),                                 \
        .release_after_ms = DT_INST_PROP(n, release_after_ms),                                     \
        .quick_release = DT_INST_PROP(n, quick_release),                                           \
        .lazy = DT_INST_PROP(n, lazy),                                                             \
        .ignore_modifiers = DT_INST_PROP(n, ignore_modifiers),                                     \
    };                                                                                             \
    BEHAVIOR_DT_INST_DEFINE(n, behavior_oneshot_mod_init, NULL, NULL,                               \
                            &behavior_oneshot_mod_config_##n, POST_KERNEL,                          \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &behavior_oneshot_mod_driver_api);

DT_INST_FOREACH_STATUS_OKAY(KP_INST)

#endif
