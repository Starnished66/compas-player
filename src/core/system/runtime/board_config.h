#ifndef BOARD_CONFIG_H
#define BOARD_CONFIG_H

#define BOARD_MIN_TOUCH_PX 40
#define BOARD_SCALE_PX_MIN(px, minimum) (BOARD_SCALE_PX(px) < (minimum) ? (minimum) : BOARD_SCALE_PX(px))
#define BOARD_V1_DRAWER_HANDLE_PAD 12

/* Per-board panel dimensions in pixels, selected by Makefile BOARD_DEFINE
 * (-DBOARD_R3PROII / -DBOARD_R3II_2025 / -DBOARD_TEMPOTEC_V1; defaults to R1).
 * Values match each panel: R1 480x800, R3Pro II 480x720, R3II 2025 320x480, V1 240x320. */
#if defined(BOARD_R3PROII)
  #define BOARD_SCREEN_WIDTH  480
  #define BOARD_SCREEN_HEIGHT 720
#elif defined(BOARD_R3II_2025)
  #define BOARD_SCREEN_WIDTH  320
  #define BOARD_SCREEN_HEIGHT 480
#elif defined(BOARD_TEMPOTEC_V1)
  #define BOARD_SCREEN_WIDTH  240
  #define BOARD_SCREEN_HEIGHT 320
#else // default to R1 config (though BOARD_R1 could be checked)
  #define BOARD_SCREEN_WIDTH  480
  #define BOARD_SCREEN_HEIGHT 800
#endif

/* The V1 panel leaves too little room for playable touch controls. */
#if defined(BOARD_TEMPOTEC_V1)
  #define BOARD_SUPPORTS_EMULATORS 0
#else
  #define BOARD_SUPPORTS_EMULATORS 1
#endif

/* Compact typography/layouts are needed on the 320px R3II and 240px V1. */
#if defined(BOARD_R3II_2025) || defined(BOARD_TEMPOTEC_V1)
  #define BOARD_COMPACT_UI 1
#else
  #define BOARD_COMPACT_UI 0
#endif

/* Edge of the square library list thumbnails (cache files v4-<hash>.<N>x<N>.bmp).
 * Smaller panels get their own cache size so a cover is never scaled while it
 * draws: 40 on the 240 px TempoTec V1, 53 on the 320 px R3 II 2025. */
#if defined(BOARD_TEMPOTEC_V1)
  #define BOARD_LIBRARY_THUMB_PX 40
#elif defined(BOARD_R3II_2025)
  #define BOARD_LIBRARY_THUMB_PX 53
#else
  #define BOARD_LIBRARY_THUMB_PX 80
#endif

/* R1 has AXP/USB-role hardware behavior. V1 has different charger/USB roles. */
#if defined(BOARD_R3PROII) || defined(BOARD_R3II_2025) || defined(BOARD_TEMPOTEC_V1)
  #define BOARD_R1_HARDWARE 0
#else
  #define BOARD_R1_HARDWARE 1
#endif

/* R1 has Next and Play/Pause, but no dedicated Previous key. */
#if defined(BOARD_R3PROII) || defined(BOARD_R3II_2025) || defined(BOARD_TEMPOTEC_V1)
  #define BOARD_HAS_PREVIOUS_BUTTON 1
#else
  #define BOARD_HAS_PREVIOUS_BUTTON 0
#endif

/* Player screen vertical split in pixels: top cover art + bottom overlay panel must equal BOARD_SCREEN_HEIGHT
 * with no gap or overlap. Must match each device's fixed-size stock theme2 PNG assets
 * (default_cover_565.png and buttom.png): R1 480+320, R3Pro II 460+260, R3II 2025 310+170, V1 120+200. */
#if defined(BOARD_R3PROII)
  #define BOARD_PLAYER_COVER_HEIGHT 460
  #define BOARD_PLAYER_OVERLAY_HEIGHT 260
#elif defined(BOARD_R3II_2025)
  #define BOARD_PLAYER_COVER_HEIGHT 310
  #define BOARD_PLAYER_OVERLAY_HEIGHT 170
#elif defined(BOARD_TEMPOTEC_V1)
  #define BOARD_PLAYER_COVER_HEIGHT 120
  #define BOARD_PLAYER_OVERLAY_HEIGHT 200
#else
  #define BOARD_PLAYER_COVER_HEIGHT 480
  #define BOARD_PLAYER_OVERLAY_HEIGHT 320
#endif

/* Scales 480 px reference-width UI literals proportionally to BOARD_SCREEN_WIDTH, rounding to the nearest pixel.
 * No-op on 480 px boards (R1, R3Pro II); shrinks widgets for narrower panels (R3II 2025, V1). */
#define BOARD_REFERENCE_WIDTH 480
#define BOARD_SCALE_PX(px) \
  ((px) >= 0 \
    ? (((px) * BOARD_SCREEN_WIDTH + (BOARD_REFERENCE_WIDTH / 2)) / BOARD_REFERENCE_WIDTH) \
    : (((px) * BOARD_SCREEN_WIDTH - (BOARD_REFERENCE_WIDTH / 2)) / BOARD_REFERENCE_WIDTH))

/* Scales 800 px reference-height vertical coordinates proportionally to BOARD_SCREEN_HEIGHT, rounding to the nearest pixel.
 * Needed separately from BOARD_SCALE_PX because R1 (480x800) and R3Pro II (480x720) share width but differ in height. */
#define BOARD_REFERENCE_HEIGHT 800
#define BOARD_SCALE_PY(px) \
  ((px) >= 0 \
    ? (((px) * BOARD_SCREEN_HEIGHT + (BOARD_REFERENCE_HEIGHT / 2)) / BOARD_REFERENCE_HEIGHT) \
    : (((px) * BOARD_SCREEN_HEIGHT - (BOARD_REFERENCE_HEIGHT / 2)) / BOARD_REFERENCE_HEIGHT))


/* Gap around a library thumbnail: the leading image sits this far from the row
 * edge and the text starts this far after it. */
#define BOARD_LIBRARY_THUMB_INSET BOARD_SCALE_PX(14)
#define BOARD_LIBRARY_THUMB_TEXT_X (BOARD_LIBRARY_THUMB_INSET + BOARD_LIBRARY_THUMB_PX + BOARD_LIBRARY_THUMB_INSET)

  /* R3 Pro II has a dedicated charger IC, MP2731, alongside the AXP2101 PMIC
 * shared with R1 -- R1 relies on the AXP2101 alone for charging. */
#if defined(BOARD_R3PROII)
  #define HAS_MP2731 1
#else
  #define HAS_MP2731 0
#endif

/* R3 Pro II's dedicated charger IC's own device node name -- only defined
 * (not defined-as-empty) on that board, matching how src/hardware/power/battery.c
 * gates its own #if defined(MP2731_CHARGER_DEVICE) use of it. On the R3Pro
 * II, the "battery" power-supply node's own "status" attribute is stuck
 * reporting "Discharging" even while actually charging (its "capacity"
 * attribute is unaffected and stays accurate); the MP2731 charger IC
 * exposes its own power-supply node with a correct "status" attribute, so
 * that node is used for status specifically on this board instead. */
#if defined(BOARD_R3PROII)
  #define MP2731_CHARGER_DEVICE "mp2731-charger"
#endif

/* Per-board stock AXP2101 charge-voltage baseline from each firmware's axp2101.ko charge_voltage_limit:
 * R1 = 4 (4.35 V), R3Pro II and R3II 2025 = 5 (4.40 V).
 * AXP_REG_VOLTAGE low 3 bits: 1=4.0V, 2=4.1V, 3=4.2V, 4=4.35V, 5=4.4V. */
#if defined(BOARD_R3PROII) || defined(BOARD_R3II_2025)
  #define AXP_VOLTAGE_BASELINE 5u
#else
  #define AXP_VOLTAGE_BASELINE 4u
#endif

#endif /* BOARD_CONFIG_H */
