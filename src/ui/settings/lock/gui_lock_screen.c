#include "gui_lock_screen.h"
#include "../../text/rendering/ui_label_text.h"
#include "../../text/i18n/i18n.h"
#include "../../shell/gui_navigation.h"
#include "../../shell/gui_shell.h"
#include "../../appearance/gui_theme.h"
#include "../../player/screen/gui_player.h"
#include "../../../core/system/runtime/app_clock.h"
#include "../../assets/assets.h"
#include "../../widgets/builders/screen_builders.h"
#include "../../../hardware/indicators/backlight.h"
#include "../../application/gui.h"
#include "../../../hardware/input/hw_buttons.h"
#include "../../text/rendering/fallback_font.h"
#include "../../../hardware/power/battery.h"
#include "../../effects/frosted_glass.h"
#include "../../effects/artwork_scrim.h"
#include "../../../core/ui/display/rgb565_image.h"
#include "../../../library/artwork/albumart/albumart.h"
#include "../../../library/artwork/decode/cover_decode.h"
#include "../../../library/artwork/cache/image_thumb.h"
#include <pthread.h>
#include <stdatomic.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static lv_obj_t * lock_screen = NULL;
static lv_obj_t * lock_image_obj = NULL;
static lv_obj_t * lock_clock_label = NULL;
static lv_obj_t * lock_swipe_hint = NULL;
static int lock_hint_button_mode = -1;
static lv_obj_t * lock_date_label, * lock_battery_label;
static lv_obj_t * lock_backdrop, * lock_metadata, * lock_metadata_image;
static lv_obj_t * lock_title, * lock_artist;
static lv_obj_t * lock_top_dim, * lock_bottom_dim;
static uint32_t lock_cached_background;
static bool lock_composite_valid;
static gui_lock_screen_image_fit_t current_fit;
static lv_image_dsc_t lock_photo_dsc, lock_backdrop_dsc;
static uint16_t * lock_photo_pixels;
static uint8_t * lock_backdrop_pixels;
static char lock_photo_path[256];
static char lock_cached_photo_path[256];
static bool lock_photo_cache_valid;
static gui_lock_screen_image_fit_t lock_cached_photo_fit;
static gui_lock_screen_mode_t lock_cached_art_mode;
static uint64_t lock_cached_cover_generation;
static pthread_t lock_art_thread;
static bool lock_art_running;
static bool lock_art_discard_result;
static atomic_bool lock_art_done, lock_art_cancel;
static lv_timer_t * lock_art_timer;
typedef struct {
    gui_lock_screen_mode_t mode;
    gui_lock_screen_image_fit_t fit;
    uint64_t cover_generation;
    char path[256];
    uint16_t * pixels;
    int width, height;
    uint8_t * backdrop;
    uint32_t background_rgb;
    bool composed;
} lock_art_job_t;
static lock_art_job_t lock_art_job;
static void update_lock_art(void);
static void stop_lock_art(void);
typedef struct {
    lv_obj_t * image;
    lv_timer_t * timer;
    lv_image_dsc_t descriptor;
    uint16_t * pixels;
} lock_preview_t;
static lock_preview_t * lock_preview;
static void refresh_lock_preview(void);
static void refresh_lock_preview_async_cb(void * unused);
static lv_timer_t * lock_clock_timer = NULL;
static lv_timer_t * lock_touch_timer = NULL;
static lv_timer_t * lock_unlock_timer = NULL;
static bool wake_unlock_override = false;

static gui_lock_screen_mode_t current_mode = LOCK_SCREEN_MODE_OFF;
static bool current_clock_24h = true;

static void stop_timers(void);
static void update_lock_swipe_hint(void);
static void lock_unlock_after_hardware_chord_cb(lv_timer_t * timer);

static bool lock_swipe_was_pressed = false;
static bool lock_swipe_candidate = false;
static bool lock_swipe_tracking = false;
static bool lock_swipe_just_confirmed = false;
static int32_t lock_swipe_touch_start_x = 0;
static int32_t lock_swipe_touch_start_y = 0;
static int32_t lock_swipe_last_v = 0;
static int32_t lock_swipe_last_velocity = 0;
static slide_transition_ctx_t * lock_swipe_ctx = NULL;
static slide_transition_ctx_t * lock_settle_ctx = NULL;
#define LOCK_SWIPE_DEADZONE 20
#define LOCK_SWIPE_SETTLE_MS 200

lv_obj_t * gui_lock_screen_get_screen(void) {
    return lock_screen;
}

bool gui_lock_screen_is_showing(void) {
    return lock_screen != NULL && lv_screen_active() == lock_screen;
}

void gui_lock_screen_set_wake_unlock_override(bool bypass) {
    wake_unlock_override = bypass;
}

bool gui_lock_screen_unlock_pending(void) {
    return lock_unlock_timer != NULL;
}

static void update_lock_swipe_hint(void) {
    if (!lock_swipe_hint) return;
    bool buttons = hw_buttons_button_lock_is_enabled();
    if (lock_hint_button_mode == (int) buttons) return;
    lock_hint_button_mode = (int) buttons;
    if (buttons)
#if defined(BOARD_R3II_2025)
        lv_label_set_text(lock_swipe_hint, TR("Hold power + turn volume up to unlock"));
#else
        lv_label_set_text(lock_swipe_hint, TR("Power + volume up to unlock"));
#endif
    else
        lv_label_set_text(lock_swipe_hint, TR("Swipe up to unlock"));
}

static void lock_unlock_after_hardware_chord_cb(lv_timer_t * timer) {
    if (timer != lock_unlock_timer) return;
    if (!gui_lock_screen_is_showing() || hw_buttons_button_lock_is_locked() ||
        !hw_buttons_button_lock_is_enabled()) {
        lv_timer_delete(timer);
        lock_unlock_timer = NULL;
        update_lock_swipe_hint();
        return;
    }
    if (gui_navigation_transition_in_progress()) return;
    lv_timer_delete(timer);
    lock_unlock_timer = NULL;
    gui_lock_screen_reset_drag_state();
    nav_pop_immediate();
}

void gui_lock_screen_button_lock_changed(bool locked) {
    if (locked) {
        update_lock_swipe_hint();
        return;
    }

    /* Disarming the plugin unlocks hardware controls but leaves a visible
     * lock screen available to dismiss with its normal swipe. */
    if (!hw_buttons_button_lock_is_enabled()) {
        if (lock_unlock_timer) {
            lv_timer_delete(lock_unlock_timer);
            lock_unlock_timer = NULL;
        }
        gui_lock_screen_reset_drag_state();
        update_lock_swipe_hint();
        return;
    }

    if (!gui_lock_screen_is_showing() || lock_unlock_timer) return;
    gui_lock_screen_reset_drag_state();
    if (!gui_navigation_transition_in_progress()) {
        nav_pop_immediate();
        return;
    }
    lock_unlock_timer = lv_timer_create(lock_unlock_after_hardware_chord_cb, 20, NULL);
}

static void update_clock_display(void) {
    if (!lock_clock_label) return;
    struct tm tm_info;
    app_clock_localtime(&tm_info);
    char buf[16];
    strftime(buf, sizeof(buf), current_clock_24h ? "%H:%M" : "%I:%M", &tm_info);
    if (!ui_label_text_matches(lock_clock_label, buf))
        lv_label_set_text(lock_clock_label, buf);
    const char * days[] = { TR("Sunday"), TR("Monday"), TR("Tuesday"), TR("Wednesday"), TR("Thursday"), TR("Friday"), TR("Saturday") };
    const char * months[] = { TR("January"), TR("February"), TR("March"), TR("April"), TR("May"), TR("June"), TR("July"), TR("August"), TR("September"), TR("October"), TR("November"), TR("December") };
    snprintf(buf, sizeof(buf), "%d", tm_info.tm_mday);
    char date[96];
    snprintf(date, sizeof(date), "%s, %s %s", days[tm_info.tm_wday], buf, months[tm_info.tm_mon]);
    if (!ui_label_text_matches(lock_date_label, date))
        lv_label_set_text(lock_date_label, date);
    int percent = battery_get_display_percent();
    if (percent >= 0) snprintf(buf, sizeof(buf), "%d%%", percent);
    else buf[0] = '\0';
    if (!ui_label_text_matches(lock_battery_label, buf))
        lv_label_set_text(lock_battery_label, buf);
    if (lock_metadata) {
        char title[256], artist[256], album[256];
        double duration;
        bool loaded = gui_plugin_get_now_playing(title, sizeof(title), artist, sizeof(artist), album, sizeof(album), &duration);
        if (loaded) {
            if (!ui_label_text_matches(lock_title, title)) lv_label_set_text(lock_title, title);
            if (!ui_label_text_matches(lock_artist, artist)) lv_label_set_text(lock_artist, artist);
            lv_obj_remove_flag(lock_metadata, LV_OBJ_FLAG_HIDDEN);
        } else lv_obj_add_flag(lock_metadata, LV_OBJ_FLAG_HIDDEN);
    }
}

static void lock_clock_timer_cb(lv_timer_t * timer) {
    lock_preview_t * preview = lv_timer_get_user_data(timer);
    if (current_mode == LOCK_SCREEN_MODE_OFF) return;
    if (preview) {
        if (preview != lock_preview || !backlight_screen_is_on() ||
            lv_obj_get_screen(preview->image) != lv_screen_active()) return;
        char previous[16];
        snprintf(previous, sizeof(previous), "%s", lv_label_get_text(lock_clock_label));
        update_clock_display();
        if (strcmp(previous, lv_label_get_text(lock_clock_label)) != 0) refresh_lock_preview();
        return;
    }
    if (!backlight_screen_is_on()) { lv_timer_pause(timer); return; }
    update_clock_display();
}

static uint32_t lock_image_fit_scale(int32_t image_w, int32_t image_h,
                                     int32_t output_w, int32_t output_h,
                                     bool cover) {
    uint32_t scale_x = cover
        ? ((uint32_t) output_w * 256U + (uint32_t) image_w - 1U) / (uint32_t) image_w
        : ((uint32_t) output_w * 256U) / (uint32_t) image_w;
    uint32_t scale_y = cover
        ? ((uint32_t) output_h * 256U + (uint32_t) image_h - 1U) / (uint32_t) image_h
        : ((uint32_t) output_h * 256U) / (uint32_t) image_h;
    uint32_t scale = cover ? (scale_x > scale_y ? scale_x : scale_y)
                           : (scale_x < scale_y ? scale_x : scale_y);
    return scale == 0 ? 1 : scale;
}

/* Compute the same 256-based scaling used by album-art lock screens. The
 * custom image is first loaded at natural size so the R1 LVGL build can
 * provide its dimensions without newer image-decoder APIs. */
static void fit_lock_image(lv_obj_t * image, gui_lock_screen_image_fit_t fit) {
    if (fit == LOCK_SCREEN_IMAGE_FIT_NATURAL) {
        lv_obj_set_size(image, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_align(image, LV_ALIGN_CENTER);
        lv_image_set_inner_align(image, LV_IMAGE_ALIGN_DEFAULT);
        lv_image_set_scale(image, 256);
        return;
    }

    lv_obj_set_size(image, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_align(image, LV_ALIGN_CENTER);
    lv_image_set_inner_align(image, LV_IMAGE_ALIGN_DEFAULT);
    lv_image_set_scale(image, 256);
    lv_obj_update_layout(image);

    int32_t image_w = lv_obj_get_width(image);
    int32_t image_h = lv_obj_get_height(image);
    int32_t screen_w = lv_obj_get_width(lock_screen);
    int32_t screen_h = lv_obj_get_height(lock_screen);
    uint32_t scale = 256;
    if (image_w > 0 && image_h > 0 && screen_w > 0 && screen_h > 0) {
        bool cover = fit == LOCK_SCREEN_IMAGE_FIT_COVER;
        scale = lock_image_fit_scale(image_w, image_h, screen_w, screen_h, cover);
    }

    lv_obj_set_size(image, LV_PCT(100), LV_PCT(100));
    lv_obj_set_align(image, LV_ALIGN_CENTER);
    lv_image_set_inner_align(image, LV_IMAGE_ALIGN_CENTER);
    lv_image_set_scale(image, scale);
}

static bool lock_art_should_cancel(void * unused) {
    (void)unused;
    return atomic_load(&lock_art_cancel);
}

/* JPEG/PNG photo decode, same accommodation as the album thumbnail worker. */
#define LOCK_ART_THREAD_STACK_SIZE (4 * 1024 * 1024)

/* The two black shades behind the clock and the metadata. The live objects
 * show them until the worker's composition, which bakes the same gradients,
 * replaces them. */
typedef struct {
    int32_t height;
    lv_opa_t top_opa, bottom_opa;
} lock_shade_t;
static const lock_shade_t lock_top_shade = { BOARD_SCREEN_HEIGHT / 3, LV_OPA_60, LV_OPA_TRANSP };
static const lock_shade_t lock_bottom_shade = { BOARD_SCREEN_HEIGHT / 2, LV_OPA_TRANSP, LV_OPA_80 };

static lv_grad_dsc_t lock_shade_gradient(const lock_shade_t * shade) {
    lv_grad_dsc_t gradient = { .dir = LV_GRAD_DIR_VER, .stops_count = 2 };
    gradient.stops[0].opa = shade->top_opa;
    gradient.stops[1].opa = shade->bottom_opa;
    gradient.stops[1].frac = 255;
    return gradient;
}

/* The worker replaces its private source with one screen-sized composition.
 * The undimmed blur stays separate for the metadata card. */
static void compose_lock_art(lock_art_job_t * job) {
    if (job->mode != LOCK_SCREEN_MODE_CLOCK && !job->pixels) return;
    int scale = 256;
    if (job->pixels && job->fit != LOCK_SCREEN_IMAGE_FIT_NATURAL) {
        bool cover = job->fit == LOCK_SCREEN_IMAGE_FIT_COVER;
        scale = (int) lock_image_fit_scale(job->width, job->height,
                                           BOARD_SCREEN_WIDTH, BOARD_SCREEN_HEIGHT, cover);
    }
    lv_grad_dsc_t top = lock_shade_gradient(&lock_top_shade);
    lv_grad_dsc_t bottom = lock_shade_gradient(&lock_bottom_shade);
    artwork_scrim_band_t top_band = { &top, 0, lock_top_shade.height };
    artwork_scrim_band_t bottom_band = { &bottom, BOARD_SCREEN_HEIGHT - lock_bottom_shade.height,
                                         lock_bottom_shade.height };
    uint16_t * composed = artwork_scrim_compose_rgb565(job->pixels, job->width, job->height,
        scale, job->fit == LOCK_SCREEN_IMAGE_FIT_CONTAIN ? (const uint16_t *)job->backdrop : NULL,
        BOARD_SCREEN_WIDTH, BOARD_SCREEN_HEIGHT, job->background_rgb, &top_band, &bottom_band,
        lock_art_should_cancel, NULL);
    if (!composed) return;
    free(job->pixels);
    job->pixels = composed;
    job->width = BOARD_SCREEN_WIDTH;
    job->height = BOARD_SCREEN_HEIGHT;
    job->composed = true;
}

static void * lock_art_worker(void * unused) {
    (void)unused;
#ifdef __linux__
    (void) prctl(PR_SET_NAME, "lockart");
#endif
    install_thread_crash_altstack(); /* see its own comment (main.c) */
    lock_art_job_t * job = &lock_art_job;
    if (job->mode == LOCK_SCREEN_MODE_IMAGE) {
        uint8_t * data = NULL;
        uint32_t size = 0;
        if (albumart_load_file_ex(job->path, &data, &size, 16U * 1024U * 1024U,
                                  ARTWORK_PRIO_PLAYER) == ALBUMART_LOAD_OK) {
            int native_w, native_h;
            if (image_thumb_native_size(data, size, &native_w, &native_h)) {
                if (job->fit == LOCK_SCREEN_IMAGE_FIT_COVER) {
                    /* Decode directly to the destination crop: thin images
                     * cannot overflow LVGL's zoom range or leave bars. */
                    job->width = BOARD_SCREEN_WIDTH;
                    job->height = BOARD_SCREEN_HEIGHT;
                } else if (job->fit == LOCK_SCREEN_IMAGE_FIT_NATURAL &&
                           native_w <= MAX_PLAYER_COVER_SIDE && native_h <= MAX_PLAYER_COVER_SIDE) {
                    job->width = native_w;
                    job->height = native_h;
                } else {
                    image_thumb_fit(native_w, native_h, BOARD_SCREEN_WIDTH, BOARD_SCREEN_HEIGHT,
                                    &job->width, &job->height);
                }
                cover_decode_to_rgb565_ex(data, size, job->width, job->height,
                                         ARTWORK_PRIO_PLAYER, lock_art_should_cancel, NULL,
                                         &job->pixels);
            }
            free(data);
        }
    }
    if (job->pixels && !lock_art_should_cancel(NULL)) {
        job->backdrop = frosted_glass_blur_rgb565(job->pixels, job->width, job->height,
                        BOARD_SCREEN_WIDTH, BOARD_SCREEN_HEIGHT, 5, 3, 3, 4, false);
    }
    if (!lock_art_should_cancel(NULL)) compose_lock_art(job);
    atomic_store_explicit(&lock_art_done, true, memory_order_release);
    return NULL;
}

static void stop_lock_art(void) {
    if (lock_art_timer) {
        lv_timer_delete(lock_art_timer);
        lock_art_timer = NULL;
    }
    if (lock_art_running) {
        atomic_store(&lock_art_cancel, true);
        pthread_join(lock_art_thread, NULL);
        lock_art_running = false;
    }
    free(lock_art_job.pixels);
    free(lock_art_job.backdrop);
    memset(&lock_art_job, 0, sizeof(lock_art_job));
}

static void show_lock_composite(void) {
    if (lv_image_get_src(lock_image_obj) != &lock_photo_dsc) {
        lv_image_set_src(lock_image_obj, &lock_photo_dsc);
        fit_lock_image(lock_image_obj, LOCK_SCREEN_IMAGE_FIT_NATURAL);
    }
    lv_obj_remove_flag(lock_image_obj, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(lock_backdrop, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(lock_top_dim, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(lock_bottom_dim, LV_OBJ_FLAG_HIDDEN);
}

/* Detach every consumer before releasing either owned plane. Callers choose
 * the fallback only after the old source has been invalidated. */
static void release_lock_art_images(void) {
    if (lock_image_obj) {
        lv_image_set_src(lock_image_obj, NULL);
        lv_obj_add_flag(lock_image_obj, LV_OBJ_FLAG_HIDDEN);
    }
    if (lock_backdrop) {
        lv_image_set_src(lock_backdrop, NULL);
        lv_obj_add_flag(lock_backdrop, LV_OBJ_FLAG_HIDDEN);
    }
    if (lock_metadata_image) {
        lv_image_set_src(lock_metadata_image, NULL);
        lv_obj_add_flag(lock_metadata_image, LV_OBJ_FLAG_HIDDEN);
    }
    lv_image_cache_drop(&lock_photo_dsc);
    lv_image_cache_drop(&lock_backdrop_dsc);
    free(lock_photo_pixels);
    free(lock_backdrop_pixels);
    lock_photo_pixels = NULL;
    lock_backdrop_pixels = NULL;
    memset(&lock_photo_dsc, 0, sizeof(lock_photo_dsc));
    memset(&lock_backdrop_dsc, 0, sizeof(lock_backdrop_dsc));
    lock_composite_valid = false;
    lock_photo_cache_valid = false;
    lock_cached_art_mode = LOCK_SCREEN_MODE_OFF;
    if (lock_top_dim) lv_obj_remove_flag(lock_top_dim, LV_OBJ_FLAG_HIDDEN);
    if (lock_bottom_dim) lv_obj_remove_flag(lock_bottom_dim, LV_OBJ_FLAG_HIDDEN);
}

static void adopt_lock_photo(void) {
    if (lock_art_job.pixels && (lock_art_job.composed || lock_art_job.mode == LOCK_SCREEN_MODE_IMAGE)) {
        snprintf(lock_cached_photo_path, sizeof(lock_cached_photo_path), "%s", lock_art_job.path);
        lock_photo_cache_valid = lock_art_job.backdrop != NULL;
        lock_cached_photo_fit = lock_art_job.fit;
        lv_image_set_src(lock_image_obj, NULL);
        lv_image_cache_drop(&lock_photo_dsc);
        free(lock_photo_pixels);
        lock_photo_pixels = lock_art_job.pixels;
        lock_art_job.pixels = NULL;
        rgb565_image_descriptor_init(&lock_photo_dsc, lock_photo_pixels,
                                     lock_art_job.width, lock_art_job.height);
        if (!lock_art_job.composed) {
            lv_image_set_src(lock_image_obj, &lock_photo_dsc);
            fit_lock_image(lock_image_obj, current_fit);
            lv_obj_remove_flag(lock_image_obj, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void adopt_lock_backdrop(void) {
    if (lock_art_job.backdrop) {
        lv_image_set_src(lock_backdrop, NULL);
        lv_image_set_src(lock_metadata_image, NULL);
        lv_image_cache_drop(&lock_backdrop_dsc);
        free(lock_backdrop_pixels);
        lock_backdrop_pixels = lock_art_job.backdrop;
        lock_art_job.backdrop = NULL;
        rgb565_image_descriptor_init(&lock_backdrop_dsc, lock_backdrop_pixels,
                                     BOARD_SCREEN_WIDTH, BOARD_SCREEN_HEIGHT);
        if (!lock_art_job.composed && current_fit == LOCK_SCREEN_IMAGE_FIT_CONTAIN) {
            lv_image_set_src(lock_backdrop, &lock_backdrop_dsc);
            fit_lock_image(lock_backdrop, LOCK_SCREEN_IMAGE_FIT_NATURAL);
            lv_obj_remove_flag(lock_backdrop, LV_OBJ_FLAG_HIDDEN);
        }
        lv_image_set_src(lock_metadata_image, &lock_backdrop_dsc);
        lv_obj_set_size(lock_metadata_image, BOARD_SCREEN_WIDTH, BOARD_SCREEN_HEIGHT);
        lv_obj_update_layout(lock_metadata);
        lv_obj_set_pos(lock_metadata_image, -lv_obj_get_x(lock_metadata), -lv_obj_get_y(lock_metadata));
        lv_obj_remove_flag(lock_metadata_image, LV_OBJ_FLAG_HIDDEN);
        lock_cached_art_mode = lock_art_job.mode;
        lock_cached_cover_generation = lock_art_job.cover_generation;
    }
}

static void lock_art_poll_cb(lv_timer_t * timer) {
    (void)timer;
    if (!atomic_load_explicit(&lock_art_done, memory_order_acquire) || gui_navigation_transition_in_progress()) return;
    pthread_join(lock_art_thread, NULL);
    lock_art_running = false;
    if (lock_art_discard_result) {
        lock_art_discard_result = false;
        stop_lock_art();
        return;
    }
    adopt_lock_photo();
    adopt_lock_backdrop();
    if (lock_art_job.composed) {
        lock_composite_valid = true;
        lock_cached_art_mode = lock_art_job.mode;
        lock_cached_cover_generation = lock_art_job.cover_generation;
        lock_cached_photo_fit = lock_art_job.fit;
        lock_cached_background = lock_art_job.background_rgb;
        show_lock_composite();
    }
    if (lock_art_job.mode == LOCK_SCREEN_MODE_IMAGE && !lock_photo_cache_valid && !lock_photo_dsc.data &&
        (gui_lock_screen_is_showing() || (lock_preview && gui_navigation_contains(lv_obj_get_screen(lock_preview->image)))))
        show_info_toast(TR("Could not load lock screen photo"));
    stop_lock_art();
    /* Image and visibility setters invalidate the changed regions. */
    refresh_lock_preview();
}

static bool lock_composite_matches(const lv_image_dsc_t * cover, uint64_t generation,
                                   uint32_t background) {
    return lock_composite_valid && lock_photo_dsc.data && lock_cached_art_mode == current_mode &&
        lock_cached_photo_fit == current_fit && lock_cached_background == background &&
        (current_mode == LOCK_SCREEN_MODE_CLOCK ||
         (current_mode == LOCK_SCREEN_MODE_ALBUM_ART && cover && cover->data &&
          lock_cached_cover_generation == generation) ||
         (current_mode == LOCK_SCREEN_MODE_IMAGE && lock_photo_cache_valid &&
          strcmp(lock_cached_photo_path, lock_photo_path) == 0));
}

static void start_lock_art_worker(void) {
    atomic_store(&lock_art_done, false);
    atomic_store(&lock_art_cancel, false);
    pthread_attr_t attr;
    pthread_attr_t * attr_ptr = NULL;
    bool attr_initialized = pthread_attr_init(&attr) == 0;
    if (attr_initialized &&
        pthread_attr_setstacksize(&attr, LOCK_ART_THREAD_STACK_SIZE) == 0)
        attr_ptr = &attr;
    int create_rc = pthread_create(&lock_art_thread, attr_ptr, lock_art_worker, NULL);
    if (attr_initialized) pthread_attr_destroy(&attr);
    if (create_rc != 0) {
        stop_lock_art();
        return;
    }
    lock_art_running = true;
    lock_art_timer = lv_timer_create(lock_art_poll_cb, 40, NULL);
}

static bool prepare_lock_art_source(const lv_image_dsc_t * cover) {
    if (current_mode == LOCK_SCREEN_MODE_IMAGE) {
        snprintf(lock_art_job.path, sizeof(lock_art_job.path), "%s", lock_photo_path);
    } else if (current_mode == LOCK_SCREEN_MODE_ALBUM_ART) {
        if (!cover || !cover->data) return false;
        lock_art_job.width = cover->header.w;
        lock_art_job.height = cover->header.h;
        size_t bytes = (size_t)cover->header.w * cover->header.h * 2;
        if (cover->header.cf != LV_COLOR_FORMAT_RGB565 || cover->header.stride != cover->header.w * 2 ||
            !bytes || bytes > cover->data_size) return false;
        lock_art_job.pixels = malloc(bytes);
        if (!lock_art_job.pixels) return false;
        memcpy(lock_art_job.pixels, cover->data, bytes);
    }
    return true;
}

static void update_lock_art(void) {
    if (lock_art_discard_result) {
        stop_lock_art();
        lock_art_discard_result = false;
    }
    uint64_t generation = 0;
    const lv_image_dsc_t * cover = gui_player_get_current_cover_dsc(&generation);
    uint32_t background = lv_color_to_u32(lv_obj_get_style_bg_color(lock_screen, 0)) & 0xFFFFFF;
    bool same_source = current_mode == LOCK_SCREEN_MODE_CLOCK ||
        (current_mode == LOCK_SCREEN_MODE_ALBUM_ART && lock_art_job.cover_generation == generation) ||
        (current_mode == LOCK_SCREEN_MODE_IMAGE && strcmp(lock_art_job.path, lock_photo_path) == 0);
    if (lock_art_running && lock_art_job.mode == current_mode &&
        lock_art_job.fit == current_fit && lock_art_job.background_rgb == background && same_source) return;
    bool cached = lock_composite_matches(cover, generation, background);
    if (cached) {
        show_lock_composite();
        if (current_mode != LOCK_SCREEN_MODE_CLOCK && lock_backdrop_dsc.data)
            lv_obj_remove_flag(lock_metadata_image, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    stop_lock_art();
    release_lock_art_images();
    if (current_mode == LOCK_SCREEN_MODE_CLOCK)
        lv_obj_add_flag(lock_image_obj, LV_OBJ_FLAG_HIDDEN);
    else if (current_mode == LOCK_SCREEN_MODE_ALBUM_ART) {
        lv_image_set_src(lock_image_obj, cover && cover->data ? (const void *)cover :
                         (const void *)asset_path("playing_plane/default_cover_565.png"));
        fit_lock_image(lock_image_obj, current_fit);
        lv_obj_remove_flag(lock_image_obj, LV_OBJ_FLAG_HIDDEN);
    }
    lock_art_job.mode = current_mode;
    lock_art_job.fit = current_fit;
    lock_art_job.cover_generation = generation;
    lock_art_job.background_rgb = background;
    if (!prepare_lock_art_source(cover)) return;
    start_lock_art_worker();
}

static void lock_settle_done_cb(lv_anim_t * a) {
    lock_settle_ctx = NULL;
    slide_transition_done_cb(a);
}

static void lock_touch_timer_cb(lv_timer_t * timer) {
    (void) timer;
    if (!gui_lock_screen_is_showing()) return;
    if (!backlight_screen_is_on()) { lv_timer_pause(timer); return; }
    if (hw_buttons_button_lock_is_enabled()) {
        update_lock_swipe_hint();
        gui_lock_screen_reset_drag_state();
        return;
    }

    lv_indev_t * indev = find_pointer_indev();
    if (!indev) return;

    bool pressed = (lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED);
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    int32_t screen_height = lv_display_get_vertical_resolution(lv_display_get_default());

    if (pressed && !lock_swipe_was_pressed) {
        lock_swipe_candidate = true;
        lock_swipe_touch_start_x = p.x;
        lock_swipe_touch_start_y = p.y;
        lock_swipe_tracking = false;
    }

    if (pressed && lock_swipe_candidate && !lock_swipe_tracking) {
        int32_t dx = p.x - lock_swipe_touch_start_x;
        int32_t dy = p.y - lock_swipe_touch_start_y;
        int32_t adx = dx < 0 ? -dx : dx;
        int32_t ady = dy < 0 ? -dy : dy;

        if (adx >= BOARD_SCALE_PX(LOCK_SWIPE_DEADZONE) || ady >= BOARD_SCALE_PX(LOCK_SWIPE_DEADZONE)) {
            if (dy < 0 && ady > adx) {
                lv_obj_t * target = gui_navigation_get_screen_at(gui_navigation_get_depth() - 2);
                if (target) {
                    lock_swipe_ctx = begin_slide_transition_ex(target, true, true, true);
                    if (lock_swipe_ctx) {
                        lock_swipe_ctx->commit = false;
                        lock_swipe_tracking = true;
                        lock_swipe_just_confirmed = true;
                        lock_swipe_last_v = 0;
                        lock_swipe_last_velocity = 0;
                        lv_indev_wait_release(indev);
                    }
                }
            } else if (adx > ady && !lv_indev_get_scroll_obj(indev)) {
                lv_indev_wait_release(indev);
            }
            lock_swipe_candidate = false;
        }
    }

    /* Deliberately a separate `if`, not `else if` chained to the deadzone-
     * confirm block above -- on the exact tick the deadzone confirms and
     * sets lock_swipe_tracking, this block must ALSO run so lock_swipe_
     * last_v/last_velocity are sampled from the real touch position right
     * away, not left at the confirm block's own zero-initialization. A fast
     * flick that crosses the deadzone and releases on the very next tick
     * would otherwise see last_v/last_velocity still 0 at release and
     * wrongly fall through to the halfway-position cancel path despite the
     * confirmed upward movement. just_confirmed still defers only the frame
     * PRESENTATION (slide_transition_anim_x_cb) to the next tick, not this
     * position sampling -- matching gui_shell_gestures.c's home-swipe/back-swipe. */
    if (pressed && lock_swipe_tracking) {
        int32_t v = p.y - lock_swipe_touch_start_y;
        if (v < -screen_height) v = -screen_height;
        if (v > 0) v = 0;

        int32_t delta = v - lock_swipe_last_v;
        if (delta != 0) lock_swipe_last_velocity = delta;
        lock_swipe_last_v = v;

        if (lock_swipe_just_confirmed) {
            lock_swipe_just_confirmed = false;
        } else {
            slide_transition_anim_x_cb(lock_swipe_ctx, v);
        }
    }

    if (!pressed && lock_swipe_was_pressed && lock_swipe_tracking) {
        lock_swipe_tracking = false;
        int32_t current_v = lock_swipe_last_v;
        bool commit = (lock_swipe_last_velocity < 0) ? true
                     : (lock_swipe_last_velocity > 0) ? false
                     : (current_v < -screen_height / 2);

        slide_transition_ctx_t * settle_ctx = lock_swipe_ctx;
        lock_swipe_ctx = NULL;
        lock_swipe_candidate = false;
        lock_swipe_just_confirmed = false;
        lock_swipe_was_pressed = false;

        settle_ctx->commit = commit;

        if (commit) {
            stop_timers();
            nav_pop_stack_only();
        }

        lock_settle_ctx = settle_ctx;

        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, settle_ctx);
        lv_anim_set_user_data(&a, settle_ctx);
        lv_anim_set_values(&a, current_v, commit ? -screen_height : 0);
        lv_anim_set_duration(&a, gui_anim_ms(LOCK_SWIPE_SETTLE_MS));
        lv_anim_set_exec_cb(&a, slide_transition_anim_x_cb);
        lv_anim_set_completed_cb(&a, lock_settle_done_cb);
        lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
        lv_anim_start(&a);
    }

    lock_swipe_was_pressed = pressed;
}

void gui_lock_screen_swipe_recover(void * ctx) {
    slide_transition_ctx_t * sctx = (slide_transition_ctx_t *) ctx;
    if (sctx == lock_swipe_ctx) lock_swipe_ctx = NULL;
    if (sctx == lock_settle_ctx) lock_settle_ctx = NULL;
    lock_swipe_tracking = false;
    lock_swipe_candidate = false;
    lock_swipe_just_confirmed = false;
    lock_swipe_was_pressed = false;
}

void gui_lock_screen_reset_drag_state(void) {
    if (lock_swipe_ctx) {
        slide_transition_cancel(&lock_swipe_ctx);
    }
    if (lock_settle_ctx && !lock_settle_ctx->commit) {
        slide_transition_cancel(&lock_settle_ctx);
    }
    lock_swipe_tracking = false;
    lock_swipe_candidate = false;
    lock_swipe_just_confirmed = false;
    lock_swipe_was_pressed = false;
}

static void start_timers(void) {
    /* Symmetric, not just a conditional start -- gui_lock_screen_show() can
     * be called again with a DIFFERENT mode while already showing (e.g. a
     * second screen_woke fires before the user dismisses), and this must
     * leave lock_clock_timer matching the NEW mode either way. A one-sided
     * "start if clock" here previously left a stale timer running forever
     * (until the eventual hide/teardown) after switching away from clock
     * mode without an intervening hide(). */
    if (current_mode == LOCK_SCREEN_MODE_CLOCK ||
        current_mode == LOCK_SCREEN_MODE_IMAGE ||
        current_mode == LOCK_SCREEN_MODE_ALBUM_ART) {
        if (!lock_clock_timer) {
            lock_clock_timer = lv_timer_create(lock_clock_timer_cb, 1000, NULL);
        }
    } else if (lock_clock_timer) {
        lv_timer_delete(lock_clock_timer);
        lock_clock_timer = NULL;
    }
    if (!lock_touch_timer) {
        lock_touch_timer = lv_timer_create(lock_touch_timer_cb, LV_DEF_REFR_PERIOD, NULL);
    }
    if (lock_clock_timer) lv_timer_resume(lock_clock_timer);
    if (lock_touch_timer) lv_timer_resume(lock_touch_timer);
}

static void stop_timers(void) {
    if (lock_clock_timer) {
        lv_timer_delete(lock_clock_timer);
        lock_clock_timer = NULL;
    }
    if (lock_touch_timer) {
        lv_timer_delete(lock_touch_timer);
        lock_touch_timer = NULL;
    }
}

/* Restart timers if another screen covered the lock screen and popped back
 * without going through gui_lock_screen_show(). */
static void lock_screen_loaded_cb(lv_event_t * event) {
    (void)event;
    if (current_mode == LOCK_SCREEN_MODE_OFF) return;
    update_lock_swipe_hint();
    update_clock_display();
    update_lock_art();
    if (backlight_screen_is_on()) start_timers();
}

static void lock_screen_unloaded_cb(lv_event_t * event) {
    (void)event;
    stop_timers();
    /* Retain both the composition and pending work for the next wake.
     * Source changes, rather than visibility, invalidate this cache. */
    lv_async_call(refresh_lock_preview_async_cb, NULL);
}

bool gui_lock_screen_has_background_work(bool include_photos) {
    return lock_art_running && (include_photos || lock_art_job.mode != LOCK_SCREEN_MODE_IMAGE);
}

static lv_obj_t * create_lock_dim(const lock_shade_t * shade, lv_align_t align) {
    lv_obj_t * dim = lv_obj_create(lock_screen);
    lv_obj_remove_style_all(dim);
    lv_obj_set_size(dim, LV_PCT(100), shade->height);
    lv_obj_align(dim, align, 0, 0);
    lv_obj_set_style_bg_color(dim, lv_color_black(), 0);
    lv_obj_set_style_bg_grad_color(dim, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(dim, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_main_opa(dim, shade->top_opa, 0);
    lv_obj_set_style_bg_grad_opa(dim, shade->bottom_opa, 0);
    lv_obj_set_style_bg_grad_dir(dim, LV_GRAD_DIR_VER, 0);
    return dim;
}

static void build_lock_screen_if_needed(void) {
    if (lock_screen) return;

    lock_screen = lv_obj_create(NULL);
    lv_obj_set_style_pad_all(lock_screen, 0, 0);
    lv_obj_set_style_border_width(lock_screen, 0, 0);
    lv_obj_add_style(lock_screen, &style_theme_screen_bg, 0);
    lv_obj_remove_flag(lock_screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(lock_screen, lock_screen_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
    lv_obj_add_event_cb(lock_screen, lock_screen_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);

    lock_backdrop = lv_image_create(lock_screen);
    lv_obj_add_flag(lock_backdrop, LV_OBJ_FLAG_HIDDEN);
    lock_image_obj = lv_image_create(lock_screen);
    lv_obj_align(lock_image_obj, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(lock_image_obj, LV_OBJ_FLAG_HIDDEN);

    /* Readable text without an opaque artwork card or black letterboxing. */
    lock_top_dim = create_lock_dim(&lock_top_shade, LV_ALIGN_TOP_MID);
    lock_bottom_dim = create_lock_dim(&lock_bottom_shade, LV_ALIGN_BOTTOM_MID);

    lock_clock_label = lv_label_create(lock_screen);
    lv_obj_add_style(lock_clock_label, &style_theme_text_primary, 0);
    lv_obj_set_style_text_align(lock_clock_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(lock_clock_label, &app_font_display, 0);
    lv_obj_align(lock_clock_label, LV_ALIGN_TOP_MID, 0, BOARD_SCREEN_HEIGHT / 10);
    lv_obj_add_flag(lock_clock_label, LV_OBJ_FLAG_HIDDEN);

    lock_swipe_hint = lv_label_create(lock_screen);
    lock_hint_button_mode = -1;
    lv_label_set_text(lock_swipe_hint, TR("Swipe up to unlock"));
    lv_obj_add_style(lock_swipe_hint, &style_theme_text_primary, 0);
    lv_obj_set_style_text_font(lock_swipe_hint, gui_theme_font(GUI_FONT_ROLE_SUBTEXT), 0);
    lv_obj_set_style_text_color(lock_swipe_hint, lv_color_white(), 0);
    lv_obj_set_style_text_align(lock_swipe_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(lock_swipe_hint, lv_pct(90));
    lv_obj_align(lock_swipe_hint, LV_ALIGN_BOTTOM_MID, 0, -BOARD_SCALE_PX(34));
    lock_date_label = lv_label_create(lock_screen);
    lv_obj_set_style_text_font(lock_date_label, gui_theme_font(GUI_FONT_ROLE_SUBTEXT), 0);
    lv_obj_set_style_text_color(lock_date_label, lv_color_white(), 0);
    lv_obj_set_width(lock_date_label, LV_PCT(92));
    lv_obj_set_style_text_align(lock_date_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(lock_date_label, LV_LABEL_LONG_DOT);
    lv_obj_align(lock_date_label, LV_ALIGN_TOP_MID, 0, BOARD_SCREEN_HEIGHT / 18);
    lock_battery_label = lv_label_create(lock_screen);
    lv_obj_set_style_text_font(lock_battery_label, gui_theme_font(GUI_FONT_ROLE_SUBTEXT), 0);
    lv_obj_set_style_text_color(lock_battery_label, lv_color_white(), 0);
    lv_obj_align(lock_battery_label, LV_ALIGN_TOP_MID, 0, BOARD_SCREEN_HEIGHT / 10 + app_font_display.line_height + BOARD_SCALE_PX(8));
    lv_obj_t * arrow = lv_label_create(lock_screen);
    lv_label_set_text(arrow, LV_SYMBOL_UP);
    lv_obj_set_style_text_font(arrow, LV_FONT_DEFAULT, 0);
    lv_obj_add_style(arrow, gui_theme_accent_style(), 0);
    lv_obj_align(arrow, LV_ALIGN_BOTTOM_MID, 0, -BOARD_SCALE_PX(82));
    lv_obj_t * handle = lv_obj_create(lock_screen);
    lv_obj_remove_style_all(handle);
    lv_obj_set_size(handle, BOARD_SCALE_PX(100), BOARD_SCALE_PX(4));
    lv_obj_set_style_radius(handle, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(handle, LV_OPA_COVER, 0);
    lv_obj_add_style(handle, gui_theme_accent_style(), 0);
    lv_obj_align(handle, LV_ALIGN_BOTTOM_MID, 0, -BOARD_SCALE_PX(14));
    /* Room for a two-line title and the artist; both stay centered, so a
     * one-line title does not leave a gap. The height is fixed: the frosted
     * backdrop slice below is positioned from the card's coordinates. */
    int32_t title_line = lv_font_get_line_height(&app_font_player_title);
    int32_t artist_line = lv_font_get_line_height(&app_font_player_meta);
    int32_t card_pad = BOARD_SCALE_PX(14), card_gap = BOARD_SCALE_PX(4);
    lock_metadata = lv_obj_create(lock_screen);
    lv_obj_set_size(lock_metadata, LV_PCT(90), 2 * card_pad + 2 * title_line + card_gap + artist_line);
    lv_obj_set_style_pad_all(lock_metadata, 0, 0);
    lv_obj_set_style_pad_row(lock_metadata, card_gap, 0);
    lv_obj_set_flex_flow(lock_metadata, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(lock_metadata, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_border_width(lock_metadata, 0, 0);
    lv_obj_set_style_radius(lock_metadata, BOARD_SCALE_PX(20), 0);
    lv_obj_set_style_clip_corner(lock_metadata, true, 0);
    lv_obj_set_style_bg_color(lock_metadata, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(lock_metadata, LV_OPA_60, 0);
    lv_obj_remove_flag(lock_metadata, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(lock_metadata, LV_ALIGN_BOTTOM_MID, 0, -BOARD_SCALE_PX(124));
    lock_metadata_image = lv_image_create(lock_metadata);
    lv_obj_add_flag(lock_metadata_image, LV_OBJ_FLAG_HIDDEN | LV_OBJ_FLAG_IGNORE_LAYOUT);
    lock_title = lv_label_create(lock_metadata);
    lv_obj_set_style_text_font(lock_title, &app_font_player_title, 0);
    lv_obj_set_style_text_color(lock_title, lv_color_white(), 0);
    lv_obj_set_width(lock_title, LV_PCT(90));
    lv_obj_set_style_max_height(lock_title, 2 * title_line, 0); /* longer titles end in dots */
    lv_obj_set_style_text_align(lock_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(lock_title, LV_LABEL_LONG_DOT);
    lock_artist = lv_label_create(lock_metadata);
    lv_obj_set_style_text_font(lock_artist, &app_font_player_meta, 0);
    lv_obj_set_style_text_color(lock_artist, lv_color_hex(0xC2C7CE), 0);
    lv_obj_set_width(lock_artist, LV_PCT(90));
    lv_obj_set_height(lock_artist, artist_line);
    lv_obj_set_style_text_align(lock_artist, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(lock_artist, LV_LABEL_LONG_DOT);
}

static bool prepare_lock_screen(const gui_lock_screen_options_t * options) {
    if (!options || options->mode == LOCK_SCREEN_MODE_OFF) return false;

    build_lock_screen_if_needed();

    current_mode = options->mode;
    current_clock_24h = options->clock_24h;
    lv_obj_set_style_text_color(lock_clock_label, lv_color_white(), 0);
    current_fit = options->image_fit;
    if (current_mode == LOCK_SCREEN_MODE_ALBUM_ART && current_fit == LOCK_SCREEN_IMAGE_FIT_NATURAL)
        current_fit = LOCK_SCREEN_IMAGE_FIT_COVER;
    if (current_mode == LOCK_SCREEN_MODE_IMAGE) {
        snprintf(lock_photo_path, sizeof(lock_photo_path), "%s", options->image_path);

    }
    update_clock_display();
    lv_obj_remove_flag(lock_clock_label, LV_OBJ_FLAG_HIDDEN);
    update_lock_art();

    return true;
}

static void disable_lock_screen(void) {
    gui_lock_screen_reset_drag_state();
    /* A committed swipe has already popped the navigation stack. Its
     * snapshot transition will finish loading the destination itself. */
    if (gui_lock_screen_is_showing() && !(lock_settle_ctx && lock_settle_ctx->commit))
        nav_pop_immediate();
    current_mode = LOCK_SCREEN_MODE_OFF;
    stop_timers();
    if (lock_unlock_timer) {
        lv_timer_delete(lock_unlock_timer);
        lock_unlock_timer = NULL;
    }
    stop_lock_art();
    lock_art_discard_result = false;
    release_lock_art_images();
}

bool gui_lock_screen_show(const gui_lock_screen_options_t * options) {
    if (options && options->mode == LOCK_SCREEN_MODE_OFF) {
        disable_lock_screen();
        return true;
    }
    if (wake_unlock_override) return true;
    if (!prepare_lock_screen(options)) return false;
    update_lock_swipe_hint();
    if (hw_buttons_button_lock_is_enabled())
        hw_buttons_set_button_locked(true);
    start_timers();
    if (lv_screen_active() != lock_screen) nav_push(lock_screen);
    return true;
}

static void lock_preview_deleted_cb(lv_event_t * event) {
    lock_preview_t * preview = lv_event_get_user_data(event);
    if (lock_preview == preview) lock_preview = NULL;
    if (preview->timer) lv_timer_delete(preview->timer);
    lv_image_set_src(preview->image, NULL);
    lv_image_cache_drop(&preview->descriptor);
    free(preview->pixels);
    free(preview);
}

static void refresh_lock_preview(void) {
    if (!lock_preview || !lock_screen || gui_lock_screen_is_showing()) return;
    lv_draw_buf_t * snapshot = lv_snapshot_take(lock_screen, LV_COLOR_FORMAT_RGB565);
    if (!snapshot) return;
    int width = BOARD_SCALE_PX(144);
    int height = BOARD_SCREEN_HEIGHT * width / BOARD_SCREEN_WIDTH;
    uint16_t * packed = NULL;
    const uint16_t * source = (const uint16_t *)snapshot->data;
    if (snapshot->header.stride != snapshot->header.w * 2U) {
        packed = malloc((size_t)snapshot->header.w * snapshot->header.h * 2);
        if (!packed) { lv_draw_buf_destroy(snapshot); return; }
        for (uint32_t y = 0; y < snapshot->header.h; ++y)
            memcpy(packed + y * snapshot->header.w, snapshot->data + y * snapshot->header.stride,
                   snapshot->header.w * 2U);
        source = packed;
    }
    uint16_t * pixels = cover_resize_rgb565(source, snapshot->header.w, snapshot->header.h, width, height);
    free(packed);
    lv_draw_buf_destroy(snapshot);
    if (!pixels) return;
    lv_image_set_src(lock_preview->image, NULL);
    lv_image_cache_drop(&lock_preview->descriptor);
    free(lock_preview->pixels);
    lock_preview->pixels = pixels;
    rgb565_image_descriptor_init(&lock_preview->descriptor, pixels, width, height);
    lv_image_set_src(lock_preview->image, &lock_preview->descriptor);
    gui_navigation_invalidate_back_snapshot(lv_obj_get_screen(lock_preview->image));
}

static void refresh_lock_preview_async_cb(void * unused) {
    (void)unused;
    refresh_lock_preview();
}

lv_obj_t * gui_lock_screen_create_preview(lv_obj_t * parent, const gui_lock_screen_options_t * options) {
    if (!parent || gui_lock_screen_is_showing() || !prepare_lock_screen(options)) return NULL;
    lock_preview_t * preview = calloc(1, sizeof(*preview));
    if (!preview) return NULL;
    lv_obj_t * card = lv_obj_create(parent);
    lv_obj_remove_style_all(card);
    lv_obj_set_size(card, LV_PCT(100), BOARD_SCREEN_HEIGHT * BOARD_SCALE_PX(144) / BOARD_SCREEN_WIDTH + BOARD_SCALE_PX(32));
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    preview->image = lv_image_create(card);
    lv_obj_center(preview->image);
    lv_obj_set_style_radius(preview->image, BOARD_SCALE_PX(14), 0);
    lv_obj_set_style_clip_corner(preview->image, true, 0);
    lv_obj_set_style_border_width(preview->image, BOARD_SCALE_PX(1), 0);
    lv_obj_set_style_border_color(preview->image, lv_color_hex(GUI_COLOR_BORDER), 0);
    lv_obj_add_event_cb(preview->image, lock_preview_deleted_cb, LV_EVENT_DELETE, preview);
    lock_preview = preview;
    preview->timer = lv_timer_create(lock_clock_timer_cb, 1000, preview);
    refresh_lock_preview();
    return card;
}

void gui_lock_screen_refresh(bool artwork_changed) {
    bool preview_live = lock_preview && gui_navigation_contains(lv_obj_get_screen(lock_preview->image));
    if (!lock_image_obj || current_mode == LOCK_SCREEN_MODE_OFF) return;
    if (!gui_lock_screen_is_showing() && !preview_live) {
        if (artwork_changed && current_mode == LOCK_SCREEN_MODE_ALBUM_ART) {
            uint64_t generation = 0;
            const lv_image_dsc_t * cover = gui_player_get_current_cover_dsc(&generation);
            uint64_t expected = lock_art_running ? lock_art_job.cover_generation : lock_cached_cover_generation;
            if (!cover || !cover->data || generation != expected) {
                lock_art_discard_result = true;
                atomic_store(&lock_art_cancel, true);
                release_lock_art_images();
            }
        }
        return;
    }
    if (gui_lock_screen_is_showing() && backlight_screen_is_on()) start_timers();
    update_clock_display();
    update_lock_art();
    /* Coalesce metadata changes and keep snapshot/resize out of the
     * display's REFR_READY callback. */
    lv_async_call_cancel(refresh_lock_preview_async_cb, NULL);
    lv_async_call(refresh_lock_preview_async_cb, NULL);
}

void gui_lock_screen_init(void) {
    lock_screen = NULL;
    lock_image_obj = NULL;
    lock_clock_label = NULL;
    lock_swipe_hint = NULL;
    lock_hint_button_mode = -1;
    lock_date_label = lock_battery_label = NULL;
    lock_backdrop = lock_metadata = lock_metadata_image = NULL;
    lock_title = lock_artist = NULL;
    lock_top_dim = lock_bottom_dim = NULL;
    lock_composite_valid = false;
    lock_art_discard_result = false;
    lock_clock_timer = NULL;
    lock_touch_timer = NULL;
    current_mode = LOCK_SCREEN_MODE_OFF;
}

/* Enabled lock artwork is needed on the next wake, including external
 * sessions. Only an inactive, disabled screen can surrender these images. */
void gui_lock_screen_release_memory_for_external_session(void) {
    if (current_mode != LOCK_SCREEN_MODE_OFF || !lock_screen || gui_lock_screen_is_showing() || lock_art_running ||
        (!lock_photo_pixels && !lock_backdrop_pixels)) return;
    release_lock_art_images();
}

/* Called from gui_soft_reload() (gui_reload.c), after gui_navigation_teardown()
 * has already zeroed nav_stack/nav_depth -- calling nav_pop() here (as an
 * earlier version of this function did) would read nav_stack[-1], the exact
 * out-of-bounds class of crash already found and fixed once in this reload
 * path for the Plugin Manager. A reload rebuilds the whole screen stack from
 * scratch (gui_navigation_init() loads Home again further down the same
 * sequence), so the lock screen doesn't need to navigate anywhere on its way
 * out -- it only needs to release its own owned resources. */
void gui_lock_screen_teardown(void) {
    stop_timers();
    wake_unlock_override = false;
    if (lock_unlock_timer) {
        lv_timer_delete(lock_unlock_timer);
        lock_unlock_timer = NULL;
    }
    stop_lock_art();
    lv_async_call_cancel(refresh_lock_preview_async_cb, NULL);
    lock_preview = NULL;
    if (lock_screen) {
        lv_obj_delete(lock_screen);
    }
    lv_image_cache_drop(&lock_photo_dsc);
    lv_image_cache_drop(&lock_backdrop_dsc);
    free(lock_photo_pixels);
    free(lock_backdrop_pixels);
    lock_photo_pixels = NULL;
    lock_backdrop_pixels = NULL;
    lock_photo_cache_valid = false;
    lock_composite_valid = false;
    lock_cached_art_mode = LOCK_SCREEN_MODE_OFF;
    memset(&lock_photo_dsc, 0, sizeof(lock_photo_dsc));
    memset(&lock_backdrop_dsc, 0, sizeof(lock_backdrop_dsc));
    gui_lock_screen_init();
}
