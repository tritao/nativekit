#ifndef NATIVEKIT_CLIPBOARD_H
#define NATIVEKIT_CLIPBOARD_H

/* ------------------------------------------------------------------------- */
/* Dependencies                                                              */
/* ------------------------------------------------------------------------- */

#include "nativekit.h"

/* ------------------------------------------------------------------------- */
/* C linkage                                                                 */
/* ------------------------------------------------------------------------- */

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------- */
/* Clipboard and drag-and-drop data                                          */
/* ------------------------------------------------------------------------- */

/** Header at the start of NK_EVENT_CLIPBOARD_FILES_COMPLETE data. */
typedef struct nk_clipboard_files {
    /** Number of paths in the event payload. */
    uint32_t path_count;
    /** Byte offset from this header to the packed UTF-8 path strings. */
    uint32_t strings_offset;
} nk_clipboard_files;

enum {
    /** Maximum image width or height accepted by clipboard image transfers. */
    NK_CLIPBOARD_IMAGE_MAX_DIMENSION = 8192,
    /** Maximum pixel count (width * height) accepted by clipboard image transfers. */
    NK_CLIPBOARD_IMAGE_MAX_PIXELS = 16777216
};

/** Header at the start of NK_EVENT_CLIPBOARD_IMAGE_COMPLETE data. */
typedef struct nk_clipboard_image {
    /** Image width in pixels. */
    uint32_t width;
    /** Image height in pixels. */
    uint32_t height;
    /** Byte offset from this header to the tightly packed RGBA8 pixel payload. */
    uint32_t pixels_offset;
    /** Byte length of the tightly packed RGBA8 pixel payload (width * height * 4). */
    uint32_t pixels_size;
} nk_clipboard_image;

/** Header at the start of NK_EVENT_DROP_FILES and NK_EVENT_DROP_TEXT data. */
typedef struct nk_drop_data {
    /** Drop position in the receiving window's logical coordinates. */
    int32_t x;
    /** Drop position in the receiving window's logical coordinates. */
    int32_t y;
    /** Number of dropped items in the event payload. */
    uint32_t item_count;
    /** Byte offset from this header to the packed UTF-8 item strings. */
    uint32_t strings_offset;
} nk_drop_data;

/* ------------------------------------------------------------------------- */
/* Clipboard operations                                                      */
/* ------------------------------------------------------------------------- */

/** Options for observing clipboard changes. Starting establishes a baseline. */
typedef struct nk_clipboard_watch_options {
    /** Set to sizeof(nk_clipboard_watch_options) before calling start. */
    uint32_t struct_size NK_STRUCT_SIZE;
    /** Reserved for compatible options; initialize to zero. */
    uint32_t flags;
    /** Reserved for compatible extensions; initialize to zero. */
    uint64_t reserved[2];
} nk_clipboard_watch_options;

/** Formats known to be present when a clipboard-change event was delivered. */
typedef uint32_t nk_clipboard_format_flags;
enum NK_FLAGS(nk_clipboard_format_flags) {
    /** Text can be read with nk_clipboard_read_text. */
    NK_CLIPBOARD_FORMAT_TEXT = 1u << 0,
    /** Local files can be read with nk_clipboard_read_files. */
    NK_CLIPBOARD_FORMAT_FILES = 1u << 1,
    /** HTML data is available from the native clipboard. */
    NK_CLIPBOARD_FORMAT_HTML = 1u << 2,
    /** Image data is available from the native clipboard. */
    NK_CLIPBOARD_FORMAT_IMAGE = 1u << 3
};

/** Flags carried by nk_clipboard_changed_event. */
typedef uint32_t nk_clipboard_change_flags;
enum NK_FLAGS(nk_clipboard_change_flags) {
    /** The native backend could not identify the clipboard source. */
    NK_CLIPBOARD_CHANGE_SOURCE_UNKNOWN = 1u << 0
};

/** Metadata-only payload for NK_EVENT_CLIPBOARD_CHANGED. */
typedef struct nk_clipboard_changed_event {
    /** Monotonically increasing process-local change sequence. */
    uint64_t sequence;
    /** Formats reported by the native backend, when available. */
    nk_clipboard_format_flags formats;
    /** Source/privacy metadata; no clipboard contents are included. */
    nk_clipboard_change_flags flags;
} nk_clipboard_changed_event;

/** Starts clipboard observation without emitting an initial event. */
NK_API nk_result NK_CALL nk_clipboard_watch_start(const nk_clipboard_watch_options *options,
                                                  nk_clipboard_watch *out_watch NK_OUT NK_OWNED);

/** Stops clipboard observation and unregisters native listeners. */
NK_API nk_result NK_CALL nk_clipboard_watch_stop(nk_clipboard_watch watch);

/**
 * Queries which clipboard formats are currently available without reading their
 * contents. UI thread only. Returns NK_ERROR_UNSUPPORTED where synchronous
 * clipboard inspection is not available (such as browsers).
 */
NK_API nk_result NK_CALL nk_clipboard_formats(nk_clipboard_format_flags *out_formats NK_OUT);

/** Copies UTF-8 text into the system clipboard. UI thread only. */
NK_API nk_result NK_CALL nk_clipboard_set_text(const char *text NK_UTF8);

/** Copies local paths into the clipboard as a URI list. UI thread only. */
NK_API nk_result NK_CALL
nk_clipboard_set_files(const char *const *paths NK_IN_UTF8_ARRAY(path_count), uint32_t path_count);

/**
 * Copies tightly packed RGBA8 pixels into the system clipboard. UI thread only.
 * `pixel_bytes` must equal `width * height * 4`, bounded by
 * NK_CLIPBOARD_IMAGE_MAX_DIMENSION and NK_CLIPBOARD_IMAGE_MAX_PIXELS.
 */
NK_API nk_result NK_CALL nk_clipboard_set_image(uint32_t width, uint32_t height,
                                                const uint8_t *pixels NK_IN_ARRAY(pixel_bytes),
                                                uint32_t pixel_bytes);

/**
 * Starts an asynchronous clipboard read. Completion is delivered through the
 * corresponding NK_EVENT_CLIPBOARD_* event with the returned request ID.
 * Missing clipboard content completes successfully with empty event data.
 */
NK_API nk_result NK_CALL nk_clipboard_read_text(nk_request_id *out_request NK_OUT);
/** Starts an asynchronous read of local clipboard files. */
NK_API nk_result NK_CALL nk_clipboard_read_files(nk_request_id *out_request NK_OUT);
/** Starts an asynchronous read of clipboard image pixels as tightly packed RGBA8. */
NK_API nk_result NK_CALL nk_clipboard_read_image(nk_request_id *out_request NK_OUT);

/* ------------------------------------------------------------------------- */
/* Drag-and-drop operations                                                  */
/* ------------------------------------------------------------------------- */

/** Enables or disables the text and/or local-file drop formats supported by the backend. */
NK_API nk_result NK_CALL nk_window_set_drop_enabled(nk_window window, nk_bool enabled);

/* ------------------------------------------------------------------------- */
/* Clipboard and drag-and-drop event helpers                                 */
/* ------------------------------------------------------------------------- */

/** Returned UTF-8 views remain owned by the event until nk_event_release(). */
NK_API nk_result NK_CALL nk_clipboard_event_file(const nk_event *event, uint32_t index,
                                                 const char **out_path, uint32_t *out_length);
/**
 * Extracts dimensions and a borrowed RGBA8 pixel view from an
 * NK_EVENT_CLIPBOARD_IMAGE_COMPLETE event. Returns NK_ERROR_NOT_FOUND when the
 * event carries no image. The returned pointer stays valid until nk_event_release().
 */
NK_API nk_result NK_CALL nk_clipboard_event_image(const nk_event *event, uint32_t *out_width,
                                                  uint32_t *out_height, const uint8_t **out_pixels,
                                                  uint32_t *out_pixel_bytes);
/** Returns one borrowed UTF-8 item from a drop event by zero-based index. */
NK_API nk_result NK_CALL nk_drop_event_item(const nk_event *event, uint32_t index,
                                            const char **out_item, uint32_t *out_length);

#ifdef __cplusplus
}
#endif

#endif
