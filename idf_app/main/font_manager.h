// Font manager - provides pre-rendered bitmap fonts for Unicode support
// Two font families:
// 1. Text fonts (Charis SIL) - for music metadata with full Unicode support
// 2. Icon fonts (Material Symbols) - for UI controls and status indicators

#pragma once

#include "lvgl.h"
#include <stdbool.h>

// Initialize font manager
// Call after lv_init() but before ui_init()
bool font_manager_init(void);

// Text fonts (Charis SIL) - for artist, track, album, metadata
const lv_font_t *font_manager_get_small(void);   // 22px for metadata, hints
const lv_font_t *font_manager_get_normal(void);  // 28px for artist, zone names
const lv_font_t *font_manager_get_large(void);   // 40px for track title
const lv_font_t *font_manager_get_xlarge(void);  // 56px, digits/./- and "dB" only - Dial volume readout
const lv_font_t *font_manager_get_xxlarge(void); // 112px (2x xlarge), digits/./- and "dB" only - TV/Vinyl hero volume readout
const lv_font_t *font_manager_get_db_large(void); // 44px (2x small), digits/./- and "dB" only - TV/Vinyl dB-equivalent label

// Icon fonts (Material Symbols) - for UI controls
const lv_font_t *font_manager_get_icon_small(void);   // 22px for status icons
const lv_font_t *font_manager_get_icon_normal(void);  // 28px for secondary buttons
const lv_font_t *font_manager_get_icon_large(void);   // 48px for primary buttons
const lv_font_t *font_manager_get_large_icon(void);   // 140px, volume_off/pause/play glyphs - mute screen and the playback-confirmation overlay

// Check font availability
bool font_manager_has_unicode(void);  // Text fonts loaded?
bool font_manager_has_icons(void);    // Icon fonts loaded?

// Material Icons codepoints (from MaterialIcons-Regular.ttf)
// See: https://github.com/google/material-design-icons/blob/master/font/MaterialIcons-Regular.codepoints

// Media controls
#define ICON_PLAY           "\xEE\x80\xB7"  // U+E037
#define ICON_PAUSE          "\xEE\x80\xB4"  // U+E034
#define ICON_MIC            "\xEE\x80\xA9"  // U+E029 (44px font only)
#define ICON_SKIP_PREV      "\xEE\x81\x85"  // U+E045
#define ICON_SKIP_NEXT      "\xEE\x81\x84"  // U+E044
#define ICON_REPEAT         "\xEE\x81\x80"  // U+E040 repeat (queue)
#define ICON_REPEAT_ONE     "\xEE\x81\x81"  // U+E041 repeat_one (track)
#define ICON_SHUFFLE        "\xEE\x81\x83"  // U+E043 shuffle

// Volume
#define ICON_VOLUME_UP      "\xEE\x81\x90"  // U+E050
#define ICON_VOLUME_DOWN    "\xEE\x81\x8D"  // U+E04D
#define ICON_VOLUME_MUTE    "\xEE\x81\x8E"  // U+E04E
#define ICON_VOLUME_OFF     "\xEE\x81\x8F"  // U+E04F

// Network/connectivity
#define ICON_WIFI           "\xEE\x98\xBE"  // U+E63E
#define ICON_WIFI_OFF       "\xEE\x99\x88"  // U+E648
#define ICON_BLUETOOTH      "\xEE\x86\xA7"  // U+E1A7
#define ICON_CAST           "\xEE\x8C\x87"  // U+E307
#define ICON_SPEAKER        "\xEE\x8C\xAD"  // U+E32D

// Battery icons (Lucide horizontal style)
// From lucide.ttf - horizontal battery matches UI aesthetic
#define ICON_BATTERY_EMPTY    "\xEE\x81\x93"  // U+E053 battery (empty outline)
#define ICON_BATTERY_CHARGING "\xEE\x81\x94"  // U+E054 battery-charging
#define ICON_BATTERY_FULL     "\xEE\x81\x95"  // U+E055 battery-full
#define ICON_BATTERY_LOW      "\xEE\x81\x96"  // U+E056 battery-low
#define ICON_BATTERY_MEDIUM   "\xEE\x81\x97"  // U+E057 battery-medium
#define ICON_BATTERY_WARNING  "\xEE\x8E\xAC"  // U+E3AC battery-warning

// Lucide battery font (horizontal icons)
const lv_font_t *font_manager_get_lucide_battery(void);

// Status
#define ICON_CHECK          "\xEE\x97\x8A"  // U+E5CA
#define ICON_CLOSE          "\xEE\x97\x8D"  // U+E5CD
#define ICON_ERROR          "\xEE\x80\x80"  // U+E000
#define ICON_WARNING        "\xEE\x80\x82"  // U+E002
#define ICON_INFO           "\xEE\xA2\x8E"  // U+E88E

// Music/audio
#define ICON_MUSIC_NOTE     "\xEE\x90\x85"  // U+E405
#define ICON_ALBUM          "\xEE\x80\x99"  // U+E019 (vinyl record)
#define ICON_TV             "\xEE\x8C\xB3"  // U+E333

// Settings/system
#define ICON_SETTINGS       "\xEE\xA2\xB8"  // U+E8B8
#define ICON_DOWNLOAD       "\xEF\x82\x90"  // U+F090
#define ICON_REFRESH        "\xEE\x97\x95"  // U+E5D5
#define ICON_HOME           "\xEE\xA2\x8A"  // U+E88A
#define ICON_POWER          "\xEE\xA2\xAC"  // U+E8AC (power_settings_new) - Activity picker's Power off entry/overlay (dial#63)
#define ICON_SEARCH         "\xEE\xA2\xB6"  // U+E8B6

// Navigation
#define ICON_ARROW_BACK     "\xEE\x97\x84"  // U+E5C4
#define ICON_CHEVRON_LEFT   "\xEE\x97\x8B"  // U+E5CB

// Dial-driven Fire TV directional ring (dial#55) - keyboard_arrow_*,
// a consistent 4-glyph family (unlike chevron_left/right above, which are
// outline brackets, not the solid "little triangle" markers the owner
// asked for).
#define ICON_ARROW_UP       "\xEE\x8C\x96"  // U+E316 (keyboard_arrow_up)
#define ICON_ARROW_DOWN     "\xEE\x8C\x93"  // U+E313 (keyboard_arrow_down)
#define ICON_ARROW_LEFT     "\xEE\x8C\x94"  // U+E314 (keyboard_arrow_left)
#define ICON_ARROW_RIGHT    "\xEE\x8C\x95"  // U+E315 (keyboard_arrow_right)
