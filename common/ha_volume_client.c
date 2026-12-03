#include "os_event.h"
#include "ha_volume_client.h"

#include "controller_presentation.h"
#include "ha_mute_client.h"
#include "os_mutex.h"
#include "platform/platform_display.h"
#include "platform/platform_http.h"
#include "platform/platform_log.h"
#include "platform/platform_storage.h"
#include "platform/platform_task.h"
#include "platform/platform_time.h"
#include "room_cfg.h"
#include "vinyl_client.h"
#include "voice_client.h"

#include <cJSON.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Poll cadence for number.hifi_volume/input_select.audio_input/
// input_boolean.audio_mute. Independent of the UHC/Roon poll loop in
// bridge_client.c on purpose - this must keep working even when Roon/UHC
// is unreachable - but mirrors that same loop's adaptive-interval pattern
// (see its wait_for_poll_interval()): fast while awake and charging, since
// nothing else is limiting battery life then; slower on battery, since
// there's no local reason to check three HA entities 30x/minute if nobody's
// looking at the screen; slower still once the display is asleep, when the
// only thing polling still buys is a mute/source/volume change from
// somewhere else (Harmony, the HA dashboard) showing up promptly on next
// wake rather than instantly.
#define HA_VOLUME_POLL_INTERVAL_AWAKE_CHARGING_MS 2000
#define HA_VOLUME_POLL_INTERVAL_AWAKE_BATTERY_MS 5000
#define HA_VOLUME_POLL_INTERVAL_SLEEPING_MS 30000
#define HA_VOLUME_POLL_INTERVAL_VOICE_MS 1000
#define HA_VOLUME_POLL_TASK_STACK 4096

static uint32_t poll_interval_ms(void) {
    if (voice_client_wants_fast_poll()) {
        return HA_VOLUME_POLL_INTERVAL_VOICE_MS;  // clear the red mic promptly
    }
    if (platform_display_is_sleeping()) {
        return HA_VOLUME_POLL_INTERVAL_SLEEPING_MS;
    }
    if (platform_battery_is_charging()) {
        return HA_VOLUME_POLL_INTERVAL_AWAKE_CHARGING_MS;
    }
    return HA_VOLUME_POLL_INTERVAL_AWAKE_BATTERY_MS;
}

// Rotation writes are accumulated and flushed as one HA call per burst
// rather than one call per encoder dispatch, matching the owner's wiki
// (§44.6/§47.4's Audio - Harmony Volume: accumulate, then flush on
// inactivity). A physical knob should feel closer to instant than a
// remote's held-button repeat, so this uses a much shorter quiet window
// than that automation's 500ms - tune on real hardware once flashed.
#define HA_VOLUME_DEBOUNCE_MS 90
#define HA_VOLUME_FLUSH_POLL_MS 30
#define HA_VOLUME_FLUSH_IDLE_WAIT_MS 500  // upper bound on an idle wait; new work signals the event
#define HA_VOLUME_FLUSH_TASK_STACK 4096

// common/controller_input.c's resolve_volume_ticks now passes the true
// accumulated encoder tick count straight through as the step count
// (see that file), uncapped. Whether one raw tick equals one physical
// detent hasn't been confirmed on real hardware yet - this scales
// firmware ticks to the "clicks" (0.5 dB each) audio_voice_volume
// expects. Start at 1:1 and correct after checking on hardware (e.g. a
// temporary log of raw ticks against a known number of manual clicks).
#define HA_VOLUME_TICKS_PER_CLICK 1

static os_event_t s_poll_event = OS_EVENT_INITIALIZER;   // ends the wait for the next poll
static os_event_t s_flush_event = OS_EVENT_INITIALIZER;  // new volume ticks / script / network up
static os_mutex_t s_lock = OS_MUTEX_INITIALIZER;
static rk_ha_cfg_t s_cfg;
static bool s_configured;
/* Gates every HTTP call, mirroring bridge_client_set_network_ready. lwIP's
 * TCPIP task doesn't exist yet this early in boot - firing a GET/POST
 * before esp_netif/WiFi have come up at all (not just "connected", but
 * initialized) crashes with "assert failed: tcpip_send_msg_wait_sem ...
 * Invalid mbox" (hit live on hardware: the poll task's very first,
 * undelayed loop iteration raced ahead of network init). Set from the
 * same RK_NET_EVT_GOT_IP/FAIL/AP_STARTED handling in main_idf.c that
 * already drives bridge_client_set_network_ready. */
static bool s_network_ready;
static int s_position;       // last-known volume, 0-255 position scale
static bool s_have_position;  // true once a poll has succeeded at least once

/* input_select.audio_input's current value ("Music"/"TV"/"Vinyl"), polled
 * in the same cycle as volume below rather than via a second task+stack -
 * same host/token/network-ready gate either way, and this is a single
 * tiny GET. Lets the dial reflect a source switch made from anywhere
 * (Harmony, the HA dashboard, voice), not just its own picker - needed
 * for the picker's own highlight now, and for choosing which screen to
 * show once the TV/Vinyl screens exist (a later slice). */
#define HA_CURRENT_SOURCE_MAX 16
static char s_current_source[HA_CURRENT_SOURCE_MAX];
static bool s_have_source;

/* input_boolean.audio_mute's current value, polled in the same cycle as
 * volume/source above - see ha_volume_client_get_muted's header comment.
 * ha_mute_client.c sets s_muted optimistically the instant it fires a
 * toggle (see ha_volume_client_set_muted_optimistic), so the mute screen
 * appears immediately rather than lagging behind by up to one poll
 * interval; poll_mute_once() below then reconciles it with the real
 * state every cycle regardless of who changed it (this dial, Harmony,
 * the HA dashboard). */
static bool s_muted;

/* select.x2_hub_activity's "Powered Off" state (dial#63), polled
 * separately from s_current_source above: input_select.audio_input has no
 * "Powered Off" option at all and goes stale across a power cycle (see
 * audio_x2_activity_display_sync's own comment in automations.yaml), so it
 * can never report this. select.x2_hub_activity is the X2 hub's own
 * authoritative activity, kept in sync with input_select.audio_input by
 * that same HA automation - polling it here is how the dial learns about
 * a power-off triggered from ANY source (the X2 remote's own power button,
 * HA dashboard, voice), not just this dial's picker. Lounge only - Dining
 * has no X2 hub and poll_activity_once() below no-ops there. */
static bool s_powered_off;
static bool s_have_powered_off;

/* Debounces poll_activity_once()'s off->not-off transition only (entering
 * Off is trusted immediately - see that function). Confirmed live, 12
 * October 2026: select.x2_hub_activity doesn't update atomically across a
 * real power transition - a poll can land mid-transition and briefly read
 * something other than "Powered Off", flickering the overlay off and back
 * on before the next poll re-confirms it. Requiring 2 consecutive non-off
 * reads before actually clearing the flag absorbs that one-poll blip
 * without being user-visible. Doesn't affect the optimistic path at all -
 * ha_volume_client_set_powered_off_optimistic() and
 * ha_volume_client_set_current_source_optimistic() both set s_powered_off
 * directly, bypassing this streak entirely, so a deliberate activity pick
 * from this dial's own picker still clears the overlay instantly. */
#define HA_POWERED_OFF_CLEAR_STREAK_REQUIRED 2
static int s_powered_off_clear_streak;

static int32_t s_pending_ticks;    // accumulated, not-yet-sent raw ticks
static uint64_t s_last_tick_ms;    // when a tick last landed in the burst

static void flush_task(void *arg);

static float clamp_position(float value, float max) {
    if (value < 0.0f) {
        return 0.0f;
    }
    if (value > max) {
        return max;
    }
    return value;
}

static int db_to_position(float db) {
    float position = roundf((db + 127.5f) * 2.0f);
    return (int)clamp_position(position, 255.0f);
}

// Lounge's number.hifi_volume is a dB value converted to a 0-255 position
// (db_to_position above). Dining's input_number.venu360_target_steps is
// already the position itself, 0-120 (121 discrete 0.5dB steps over
// -60..0dB - see script.venu360_gain_controller server-side; the firmware
// doesn't need to know that mapping, only the position range it reports).
//
// Dining polls the REQUESTED position (input_number.venu360_target_steps,
// the same optimistic value the HA dashboard slider is bound to), not the
// hardware-confirmed sensor.venu360_main_gain_dial_2 (fixed 9 October): the
// confirmed sensor only updates after a full write -> amp-settle ->
// bridge-poll round trip (scan_interval 2s server-side), so turning the
// encoder a few clicks fast left the dial frozen through the whole burst
// then jumping once a poll finally caught up, while the dashboard (reading
// the optimistic value) looked smooth the whole time. Trade-off accepted:
// the dial can now show a value that gets silently reverted if the amp
// write fails validation - the exact same trade-off the dashboard already
// lives with, not a new one introduced here.
static float room_volume_max(void) {
    return room_cfg_get_current() == RK_ROOM_DINING ? 120.0f : 255.0f;
}

static bool snapshot_cfg(rk_ha_cfg_t *out) {
    os_mutex_lock(&s_lock);
    bool ready = s_configured && s_network_ready;
    if (ready && out) {
        *out = s_cfg;
    }
    os_mutex_unlock(&s_lock);
    return ready;
}

void ha_volume_client_set_network_ready(bool ready) {
    os_mutex_lock(&s_lock);
    s_network_ready = ready;
    os_mutex_unlock(&s_lock);
    os_event_set(&s_flush_event);  // ticks queued before the network came up can go out now
}

static void set_cached_position(int position) {
    os_mutex_lock(&s_lock);
    s_position = position;
    s_have_position = true;
    os_mutex_unlock(&s_lock);
}

static int get_cached_position(void) {
    os_mutex_lock(&s_lock);
    int position = s_position;
    os_mutex_unlock(&s_lock);
    return position;
}

// Dining's server-side script.venu360_gain_controller (packages/venu360.yaml)
// halves its step resolution below -30dB (position 60, where dB =
// position/2 - 60): each individual {"event":"step"} call there moves the
// position by 2 units (1dB) when the CURRENT position is below 60, by 1
// unit (0.5dB) at/above it - and treats position 60 itself as the quieter
// regime only when stepping further down (delta<0), so crossing the
// boundary downward lands exactly on a whole-dB value, not a half. Real
// writes already get this right: send_steps() below replays one HTTP call
// per click against that same script, in order, so it naturally applies
// whatever increment is correct at each click's own current position.
// This mirrors that identical per-click, boundary-aware computation here
// purely for the optimistic local display (see ha_volume_client_adjust):
// a flat ticks-to-position formula under-predicts the real move whenever
// any click in the burst falls below -30dB, showing e.g. -42.5dB
// immediately after 5 quietening clicks from -40dB when the amp will
// actually land on -45dB (confirmed live 9 October - this is that fix).
// A loop, not a single formula, because a fast burst can cross the -30dB
// boundary partway through, changing the increment mid-burst. Clamping
// per-click (not just once at the end) matches the script's own
// per-call clamp, so a burst that would overshoot pins at the boundary
// instead of overshooting and settling back.
static int dining_step_position(int position, int clicks) {
    int magnitude = clicks < 0 ? -clicks : clicks;
    int step_dir = clicks > 0 ? 1 : -1;
    for (int i = 0; i < magnitude; i++) {
        int increment =
            (position < 60 || (position == 60 && step_dir < 0)) ? 2 : 1;
        position += step_dir * increment;
        if (position < 0) {
            position = 0;
        } else if (position > 120) {
            position = 120;
        }
    }
    return position;
}

static void set_cached_source(const char *source) {
    os_mutex_lock(&s_lock);
    bool changed = !s_have_source || strcmp(s_current_source, source) != 0;
    rk_strlcpy(s_current_source, source, sizeof(s_current_source));
    s_have_source = true;
    os_mutex_unlock(&s_lock);
    if (changed) {
        LOGI("Source is now '%s'", source);
    }
}

bool ha_volume_client_get_current_source(char *out, size_t len) {
    if (!out || len == 0) {
        return false;
    }
    os_mutex_lock(&s_lock);
    bool have = s_have_source;
    if (have) {
        rk_strlcpy(out, s_current_source, len);
    }
    os_mutex_unlock(&s_lock);
    return have;
}

void ha_volume_client_set_current_source_optimistic(const char *source) {
    if (!source) {
        return;
    }
    set_cached_source(source);
    // Picking a real activity always means the system isn't off anymore,
    // even before the next poll_activity_once() confirms it - otherwise
    // the Off overlay would keep showing for up to one poll interval after
    // picking Music/TV/Vinyl to turn things back on.
    ha_volume_client_set_powered_off_optimistic(false);
}

bool ha_volume_client_is_powered_off(void) {
    os_mutex_lock(&s_lock);
    bool off = s_have_powered_off && s_powered_off;
    os_mutex_unlock(&s_lock);
    return off;
}

void ha_volume_client_set_powered_off_optimistic(bool off) {
    os_mutex_lock(&s_lock);
    bool changed = !s_have_powered_off || s_powered_off != off;
    s_powered_off = off;
    s_have_powered_off = true;
    s_powered_off_clear_streak = 0;  // this is a deliberate, immediate change - no debounce in play
    os_mutex_unlock(&s_lock);
    if (changed) {
        LOGI("Powered off is now %s", off ? "true" : "false");
    }
}

bool ha_volume_client_get_muted(void) {
    os_mutex_lock(&s_lock);
    bool muted = s_muted;
    os_mutex_unlock(&s_lock);
    return muted;
}

void ha_volume_client_set_muted_optimistic(bool muted) {
    os_mutex_lock(&s_lock);
    s_muted = muted;
    os_mutex_unlock(&s_lock);
}

static bool poll_once(const rk_ha_cfg_t *cfg) {
    bool dining = room_cfg_get_current() == RK_ROOM_DINING;
    char url[128];
    snprintf(url, sizeof(url), "http://%s/api/states/%s", cfg->host,
             dining ? "input_number.venu360_target_steps" : "number.hifi_volume");

    char *resp = NULL;
    size_t resp_len = 0;
    int ret = platform_http_get_auth(url, cfg->token, &resp, &resp_len);
    if (ret != 0 || !resp) {
        platform_http_free(resp);
        return false;
    }

    cJSON *root = cJSON_Parse(resp);
    platform_http_free(resp);
    if (!root) {
        return false;
    }

    cJSON *state = cJSON_GetObjectItemCaseSensitive(root, "state");
    bool ok = false;
    if (cJSON_IsString(state) && state->valuestring) {
        char *end = NULL;
        float raw = strtof(state->valuestring, &end);
        if (end != state->valuestring) {
            float max = room_volume_max();
            int position = dining ? (int)clamp_position(roundf(raw), max)
                                   : db_to_position(raw);
            set_cached_position(position);
            controller_presentation_set_volume_range((float)position, 0.0f,
                                                      max, 1.0f);
            ok = true;
        }
    }
    cJSON_Delete(root);
    return ok;
}

static bool poll_source_once(const rk_ha_cfg_t *cfg) {
    bool dining = room_cfg_get_current() == RK_ROOM_DINING;
    char url[128];
    snprintf(url, sizeof(url), "http://%s/api/states/%s", cfg->host,
             // Dining: the display sensor, not the raw DBX readback - it reports the
             // requested source while script.venu360_select_input's ~7 s switch is
             // still running, so this poll confirms an optimistic pick instead of
             // flipping it back, and switches made from the dashboard/remote show up
             // on the next poll (HA package venu360.yaml, 3 Dec 2026).
             dining ? "sensor.venu360_input_display" : "input_select.audio_input");

    char *resp = NULL;
    size_t resp_len = 0;
    int ret = platform_http_get_auth(url, cfg->token, &resp, &resp_len);
    if (ret != 0 || !resp) {
        platform_http_free(resp);
        return false;
    }

    cJSON *root = cJSON_Parse(resp);
    platform_http_free(resp);
    if (!root) {
        return false;
    }

    cJSON *state = cJSON_GetObjectItemCaseSensitive(root, "state");
    bool ok = false;
    if (cJSON_IsString(state) && state->valuestring) {
        set_cached_source(state->valuestring);
        ok = true;
    }
    cJSON_Delete(root);
    return ok;
}

// dial#63 - see s_powered_off's own comment for why this polls a
// different entity than poll_source_once above. Dining has no X2 hub at
// all, so this is a trivial no-op success there, same shape as every
// other Dining-vs-Lounge branch in this file just choosing a different
// entity - except here there's genuinely nothing to poll instead.
static bool poll_activity_once(const rk_ha_cfg_t *cfg) {
    if (room_cfg_get_current() == RK_ROOM_DINING) {
        return true;
    }

    char url[128];
    snprintf(url, sizeof(url), "http://%s/api/states/select.x2_hub_activity", cfg->host);

    char *resp = NULL;
    size_t resp_len = 0;
    int ret = platform_http_get_auth(url, cfg->token, &resp, &resp_len);
    if (ret != 0 || !resp) {
        platform_http_free(resp);
        return false;
    }

    cJSON *root = cJSON_Parse(resp);
    platform_http_free(resp);
    if (!root) {
        return false;
    }

    cJSON *state = cJSON_GetObjectItemCaseSensitive(root, "state");
    bool ok = false;
    if (cJSON_IsString(state) && state->valuestring) {
        os_mutex_lock(&s_lock);
        bool raw_off = strcmp(state->valuestring, "Powered Off") == 0;
        bool changed = false;
        if (raw_off) {
            // Entering Off is trusted immediately - no debounce needed in
            // this direction (see s_powered_off_clear_streak's comment).
            s_powered_off_clear_streak = 0;
            changed = !s_have_powered_off || !s_powered_off;
            s_powered_off = true;
        } else if (s_powered_off) {
            if (++s_powered_off_clear_streak >= HA_POWERED_OFF_CLEAR_STREAK_REQUIRED) {
                s_powered_off = false;
                s_powered_off_clear_streak = 0;
                changed = true;
            }
            // else: stay "off" for now - debounced, not yet confirmed
        } else {
            s_powered_off_clear_streak = 0;
        }
        s_have_powered_off = true;
        bool final_off = s_powered_off;
        os_mutex_unlock(&s_lock);
        if (changed) {
            LOGI("Powered off is now %s", final_off ? "true" : "false");
        }
        ok = true;
    }
    cJSON_Delete(root);
    return ok;
}

static bool poll_mute_once(const rk_ha_cfg_t *cfg) {
    bool dining = room_cfg_get_current() == RK_ROOM_DINING;
    char url[128];
    snprintf(url, sizeof(url), "http://%s/api/states/%s", cfg->host,
             dining ? "switch.venu360_main_mute" : "input_boolean.audio_mute");

    char *resp = NULL;
    size_t resp_len = 0;
    int ret = platform_http_get_auth(url, cfg->token, &resp, &resp_len);
    if (ret != 0 || !resp) {
        platform_http_free(resp);
        return false;
    }

    cJSON *root = cJSON_Parse(resp);
    platform_http_free(resp);
    if (!root) {
        return false;
    }

    cJSON *state = cJSON_GetObjectItemCaseSensitive(root, "state");
    bool ok = false;
    if (cJSON_IsString(state) && state->valuestring) {
        os_mutex_lock(&s_lock);
        s_muted = (strcmp(state->valuestring, "on") == 0);
        os_mutex_unlock(&s_lock);
        ok = true;
    }
    cJSON_Delete(root);
    return ok;
}

static volatile bool s_poll_now;

static void poll_task(void *arg) {
    (void)arg;
    while (true) {
        rk_ha_cfg_t cfg;
        if (snapshot_cfg(&cfg)) {
            if (!poll_once(&cfg)) {
                LOGW("HA volume poll failed (host='%s')", cfg.host);
            }
            if (!poll_source_once(&cfg)) {
                LOGW("HA source poll failed (host='%s')", cfg.host);
            }
            if (!poll_activity_once(&cfg)) {
                LOGW("HA activity poll failed (host='%s')", cfg.host);
            }
            if (!poll_mute_once(&cfg)) {
                LOGW("HA mute poll failed (host='%s')", cfg.host);
            }
            {
                char src[HA_CURRENT_SOURCE_MAX];
                bool on_vinyl = ha_volume_client_get_current_source(src, sizeof(src)) &&
                                strcmp(src, "Vinyl") == 0;
                vinyl_client_poll(cfg.host, on_vinyl);
            }
            voice_client_poll(&cfg);
        }
        // Block until the next poll is due; ha_volume_client_poll_now() cuts the wait short.
        // (Was 100 ms slices: 10 wake-ups a second, all night.)
        uint32_t interval = poll_interval_ms();
        uint64_t wait_start = platform_millis();
        while (!s_poll_now) {
            uint64_t elapsed = platform_millis() - wait_start;
            if (elapsed >= interval) {
                break;
            }
            (void)os_event_wait_ms(&s_poll_event, (uint32_t)(interval - elapsed));
        }
        s_poll_now = false;
    }
}

void ha_volume_client_poll_now(void) {
    s_poll_now = true;
    os_event_set(&s_poll_event);
}

void ha_volume_client_init(void) {
    rk_ha_cfg_t cfg;
    if (!platform_storage_read_ha(&cfg) || !rk_ha_cfg_is_valid(&cfg)) {
        LOGI("HA volume control not configured (set host/token in the "
             "device's config page)");
        return;
    }

    os_mutex_lock(&s_lock);
    s_cfg = cfg;
    s_configured = true;
    os_mutex_unlock(&s_lock);

    if (platform_task_start_configured("ha_vol_poll",
                                       HA_VOLUME_POLL_TASK_STACK, poll_task,
                                       NULL) != 0) {
        LOGE("Failed to start HA volume poll task");
    } else {
        LOGI("HA volume control active (host='%s')", cfg.host);
    }

    if (platform_task_start_configured("ha_vol_flush",
                                       HA_VOLUME_FLUSH_TASK_STACK, flush_task,
                                       NULL) != 0) {
        LOGE("Failed to start HA volume flush task");
    }
}

bool ha_volume_client_is_active(void) {
    os_mutex_lock(&s_lock);
    bool configured = s_configured;
    os_mutex_unlock(&s_lock);
    return configured;
}

/* One call to script.audio_voice_volume per burst, not per dispatch and
 * not per step: that script resolves the currently-selected input's
 * helper itself, clamps 0-255, and writes the new target in a single
 * input_number.set_value. Audio - Volume Helper Changed then fires
 * exactly one remote.send_command with num_repeats = the resulting
 * delta - the same native-repeat batching already proven for Harmony's
 * held-button case (wiki §44.9, §47.2/§47.4). */
static bool send_clicks(const rk_ha_cfg_t *cfg, int32_t clicks) {
    if (clicks == 0) {
        return true;
    }
    int32_t magnitude = clicks < 0 ? -clicks : clicks;

    char url[128];
    snprintf(url, sizeof(url),
             "http://%s/api/services/script/audio_voice_volume", cfg->host);
    char body[96];
    snprintf(body, sizeof(body),
             "{\"action\":\"%s\",\"unit\":\"clicks\",\"amount\":%ld}",
             clicks > 0 ? "increase" : "decrease", (long)magnitude);

    char *resp = NULL;
    size_t resp_len = 0;
    int ret = platform_http_post_auth(url, cfg->token, body, &resp, &resp_len);
    platform_http_free(resp);
    if (ret != 0) {
        LOGW("HA volume adjust: audio_voice_volume call failed");
        return false;
    }
    return true;
}

// script.venu360_gain_controller has no "batch of N clicks" call shape like
// audio_voice_volume - it only accepts one {"event":"step","delta":±1} per
// invocation (real hardware step sequence, not a value write). So a burst
// of N clicks means N individual HTTP round trips here, not one - this
// only runs from flush_task's background task, so the extra latency isn't
// on the input path.
static bool send_steps(const rk_ha_cfg_t *cfg, int32_t clicks) {
    if (clicks == 0) {
        return true;
    }
    int32_t magnitude = clicks < 0 ? -clicks : clicks;
    int delta = clicks > 0 ? 1 : -1;

    char url[128];
    snprintf(url, sizeof(url),
             "http://%s/api/services/script/venu360_gain_controller",
             cfg->host);
    char body[48];
    snprintf(body, sizeof(body), "{\"event\":\"step\",\"delta\":%d}", delta);

    bool ok = true;
    for (int32_t i = 0; i < magnitude; i++) {
        char *resp = NULL;
        size_t resp_len = 0;
        int ret =
            platform_http_post_auth(url, cfg->token, body, &resp, &resp_len);
        platform_http_free(resp);
        if (ret != 0) {
            LOGW("HA volume adjust: venu360_gain_controller step call "
                 "failed");
            ok = false;
        }
    }
    return ok;
}

static void flush_pending(void) {
    rk_ha_cfg_t cfg;
    os_mutex_lock(&s_lock);
    /* Only actually drain s_pending_ticks once the network is up - if we
     * cleared it while not ready, a burst that happened before WiFi
     * connected would be silently lost instead of sent once it does. */
    bool ready = s_configured && s_network_ready;
    int32_t ticks = s_pending_ticks;
    if (ready) {
        cfg = s_cfg;
        s_pending_ticks = 0;
    }
    os_mutex_unlock(&s_lock);

    if (!ready || ticks == 0) {
        return;
    }
    int32_t clicks = ticks / HA_VOLUME_TICKS_PER_CLICK;
    if (clicks != 0) {
        if (room_cfg_get_current() == RK_ROOM_DINING) {
            (void)send_steps(&cfg, clicks);
        } else {
            (void)send_clicks(&cfg, clicks);
        }
    }
}

static char s_pending_script[64];
static ha_script_done_fn_t s_pending_script_done;

bool ha_volume_client_call_script_async(const char *script_entity_id,
                                        ha_script_done_fn_t done) {
    if (!script_entity_id || !script_entity_id[0] ||
        strlen(script_entity_id) >= sizeof(s_pending_script)) {
        return false;
    }
    os_mutex_lock(&s_lock);
    bool ok = s_configured && s_network_ready && s_pending_script[0] == '\0';
    if (ok) {
        memcpy(s_pending_script, script_entity_id, strlen(script_entity_id) + 1);
        s_pending_script_done = done;
    }
    os_mutex_unlock(&s_lock);
    if (ok) {
        os_event_set(&s_flush_event);
    }
    return ok;
}

static void run_pending_script(void) {
    char script[sizeof(s_pending_script)];
    ha_script_done_fn_t done;
    rk_ha_cfg_t cfg;
    os_mutex_lock(&s_lock);
    if (s_pending_script[0] == '\0') {
        os_mutex_unlock(&s_lock);
        return;
    }
    memcpy(script, s_pending_script, sizeof(script));
    done = s_pending_script_done;
    s_pending_script[0] = '\0';
    s_pending_script_done = NULL;
    cfg = s_cfg;
    os_mutex_unlock(&s_lock);

    char url[128];
    snprintf(url, sizeof(url), "http://%s/api/services/script/turn_on", cfg.host);
    char body[96];
    snprintf(body, sizeof(body), "{\"entity_id\":\"%s\"}", script);
    char *resp = NULL;
    size_t resp_len = 0;
    int ret = platform_http_post_auth(url, cfg.token, body, &resp, &resp_len);
    platform_http_free(resp);
    if (done) {
        done(ret == 0);
    }
}

static void flush_task(void *arg) {
    (void)arg;
    while (true) {
        // Wait for work. With volume ticks or a script pending, look again every
        // HA_VOLUME_FLUSH_POLL_MS (the debounce window is measured against the clock); with
        // nothing pending, block until new work signals s_flush_event (bounded, in case a signal
        // were ever missed). This was an unconditional 30 ms sleep: 33 wake-ups a second forever,
        // which alone kept the CPU from light-sleeping (issue #45).
        os_mutex_lock(&s_lock);
        bool work_pending = s_pending_ticks != 0 || s_pending_script[0] != '\0';
        os_mutex_unlock(&s_lock);
        (void)os_event_wait_ms(&s_flush_event,
                               work_pending ? HA_VOLUME_FLUSH_POLL_MS : HA_VOLUME_FLUSH_IDLE_WAIT_MS);
        run_pending_script();
        os_mutex_lock(&s_lock);
        bool due = s_pending_ticks != 0 &&
                   (platform_millis() - s_last_tick_ms) >=
                       HA_VOLUME_DEBOUNCE_MS;
        os_mutex_unlock(&s_lock);
        if (due) {
            flush_pending();
        }
    }
}

bool ha_volume_client_adjust(int32_t ticks) {
    if (ticks == 0) {
        return false;
    }
    if (!ha_volume_client_is_active()) {
        return false;
    }

    /* Turning the knob while muted un-mutes first, same as most physical
     * amps/receivers - the user turning it is clearly not trying to stay
     * muted. ha_mute_client_toggle() reads the current cached mute state
     * itself and flips it, so this only ever un-mutes here (never
     * re-mutes: get_muted() is false immediately after). Best-effort -
     * ignore failure and adjust the volume anyway rather than leaving the
     * knob unresponsive because the unmute call happened to fail. */
    if (ha_volume_client_get_muted()) {
        (void)ha_mute_client_toggle();
    }

    /* Optimistic display update happens immediately, using the full raw
     * tick count (matching the eventual click count 1:1 while
     * HA_VOLUME_TICKS_PER_CLICK stays 1) - only the actual HA call is
     * debounced, so the dial still feels instantly responsive even
     * though the network write lags slightly behind a fast spin.
     * Dining's real step size depends on the current position (see
     * dining_step_position above) - the flat formula below is only
     * correct for Lounge's uniform number.hifi_volume range. */
    int clicks = ticks / HA_VOLUME_TICKS_PER_CLICK;
    int new_position;
    if (room_cfg_get_current() == RK_ROOM_DINING) {
        new_position = dining_step_position(get_cached_position(), clicks);
    } else {
        new_position = get_cached_position() + clicks;
    }
    int max_position = (int)room_volume_max();
    if (new_position < 0) {
        new_position = 0;
    } else if (new_position > max_position) {
        new_position = max_position;
    }
    set_cached_position(new_position);
    controller_presentation_show_volume_change((float)new_position, 1.0f);

    os_mutex_lock(&s_lock);
    s_pending_ticks += ticks;
    s_last_tick_ms = platform_millis();
    os_mutex_unlock(&s_lock);
    os_event_set(&s_flush_event);
    return true;
}

void ha_volume_client_get_display(float *volume, float *volume_min,
                                  float *volume_max, float *volume_step) {
    int position = s_have_position ? get_cached_position() : 0;
    if (volume) {
        *volume = (float)position;
    }
    if (volume_min) {
        *volume_min = 0.0f;
    }
    if (volume_max) {
        *volume_max = room_volume_max();
    }
    if (volume_step) {
        *volume_step = 1.0f;
    }
}
