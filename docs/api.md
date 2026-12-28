# NativeKit API contracts

NativeKit's public headers are the normative API reference. This document
collects contracts that span more than one function.

## Calling the ABI

Include `nativekit.h` for initialization and events, then include only the
feature headers you use. NativeKit is a C ABI; C++ callers receive the same
ownership and lifetime rules and must not reinterpret opaque handles as pointers.

Every extensible input or output structure begins with `struct_size`. Initialize
the whole structure to zero, then set `struct_size = sizeof(structure)` before
the call. Zero is the default for fields added in compatible revisions. Reserved
fields and flags must remain zero. Output structures follow the same rule.

Functions returning `nk_result` return `NK_OK` on success. A failure sets a
thread-local diagnostic retrievable through `nk_last_error()`. The diagnostic is
for logging, not program logic; branch on the typed result.
`NK_ERROR_UNSUPPORTED` means the backend or runtime cannot provide an operation.
`NK_ERROR_INVALID_REQUEST` means an operation cannot complete in its current
lifecycle state.

Boolean inputs use `nk_bool`: zero is false and any non-zero value is true.
Boolean outputs are always normalized to zero or one. In language bindings,
`nk_bool` should be exposed as the binding's native boolean type.
Callers must pass only constants declared for an enum or flag type and valid
combinations of those constants. Implementations may reject unknown values.

All public strings are UTF-8. NativeKit copies inputs before returning unless a
function explicitly returns a borrowed view. Borrowed event views remain valid
only until `nk_event_release()`. Buffer-size queries include the trailing NUL;
event text lengths exclude it.

Opaque `nk_handle` values identify live resources and zero is always invalid.
`nk_request_id` identifies one asynchronous operation and is not a resource
handle, even when a language binding represents both as numbers.

## Threading

The thread that successfully calls `nk_init()` becomes the UI thread. Unless a
function is documented as thread-safe, initialization-independent, or a worker
thread stream operation, it must be called on that thread. A call made on another
thread returns `NK_ERROR_WRONG_THREAD`. `nk_last_error()` is thread-local.

The explicit exceptions are monotonic clock reads, system directory and locale
queries, `nk_wake_events()`, and opened resource-stream I/O. Platform UI objects,
event polling, and resource creation or destruction remain UI-thread operations.

## Logical executors

NativeKit describes thread affinity with logical executors rather than threads:
`NK_EXECUTOR_PLATFORM` for windows, surfaces, monitors, and presentation;
`NK_EXECUTOR_APP` for application callbacks and event delivery;
`NK_EXECUTOR_RENDER` for rendering against an immutable frame target; and
`NK_EXECUTOR_WORKER` for CPU work on arbitrary native threads. `nk_init()` binds
the platform and application executors to the calling thread. The render
executor has a thread of its own on every backend but the web, where it is an
alias of the UI thread. `nk_init_options.render_thread` chooses otherwise where
a backend can: GTK renders on its UI thread with `NK_RENDER_THREAD_UI`. A choice
the backend cannot make fails `nk_init()` with `NK_ERROR_UNSUPPORTED`.

A `GtkGLArea`'s context belongs to GTK's main thread, so GTK's render thread
draws each frame offscreen, in a GL context of its own that shares objects with
the area's (GLX on X11, EGL on Wayland), and the area copies the frame in at its
next render signal. On its UI thread GTK draws straight into the area, with no
second context, for drivers that share contexts badly. GL work outside surface
frames expects the UI thread either way.

`nk_executor_current()` reports the executor of the calling thread and returns
`NK_EXECUTOR_WORKER` for any thread that is not bound to a runtime.
`nk_executor_is_current()` answers the same question for one executor.

`nk_dispatch_to_app()` is the sanctioned path from an arbitrary native thread
back to the application executor. It enqueues a task on a bounded FIFO and wakes
the event wait; it never invokes the task directly. Queued tasks run in a
detached batch during the next `nk_poll_event()` on the application thread, and
work queued from inside a task runs on the following poll. `nk_shutdown()`
discards tasks that are still queued.

Two operations already declare the split that a real render thread will use.
Frame acquisition and presentation (`nk_surface_acquire_frame()`,
`nk_surface_present_frame()`, `nk_surface_cancel_frame()`) belong to the
platform executor, and sealed batch submission (`nkgpu_batch_submit()`) belongs
to the render executor, so a submission never owns the surface it draws into.
While the executors are aliased the `nk_init()` thread satisfies both; a call
from any other thread is rejected with `NK_ERROR_WRONG_THREAD` or
`NKGPU_ERROR_WRONG_THREAD`. With a render thread, submission runs there and
acquisition and presentation stay on the `nk_init()` thread.

## Handles

Handles identify resources without exposing native or C++ pointers. They contain
a slot and generation, so a handle becomes invalid as soon as its resource is
destroyed and cannot accidentally identify a later occupant of the same slot.
Destroying a window also invalidates all child WebView handles.

## Native-window interoperability

`nk_window_get_native()` is the only intentional escape from opaque handles. It
returns a borrowed descriptor containing pointer-sized platform values. NativeKit
retains ownership, and all values become invalid when the window is destroyed.
On GTK the descriptor identifies either an X11 display/window pair or a Wayland
display/surface pair.

`nk_window_wrap_native()` supports Win32 `HWND`, Cocoa `NSWindow`/`NSView`, X11
display/window descriptors, and GTK Wayland display/surface descriptors. The
returned handle keeps only the references needed to operate on the host window;
destroying it detaches NativeKit and never destroys the host object. GTK's
Wayland backend cannot adopt a foreign `wl_surface` as a `GdkWindow`, so a
Wayland wrapper is a descriptor-only handle: native export and destruction are
supported, while operations that require GTK ownership or a `GdkWindow` return
`NK_ERROR_UNSUPPORTED`. The host application retains its native event procedure,
delegate, or event filter. Wrapped windows therefore provide safe window
interoperation without silently replacing host event dispatch.

## Mobile hosts

Mobile applications attach a caller-owned native container with
`nk_mobile_host_attach()` instead of creating a desktop top-level window. The
returned host handle may be passed as the parent to `nk_webview_create()`.
Destroying it first destroys its NativeKit-owned WebViews and then releases the
backend reference; it never destroys the Activity, view controller, or native
container.

The host application forwards active, inactive, and background transitions with
`nk_mobile_host_set_lifecycle()`. On Android, attach must run on the main thread
and receives the current `JNIEnv*` and a `ViewGroup`. Those JNI values are used
only during the call, and the backend retains its own global reference.

Android hosts also forward Activity intents with
`nk_mobile_host_dispatch_event()`. The Java `NativeKitHost.dispatchIntent()`
wrapper supplies the JNI details: call it for the Activity's initial
`getIntent()` after attaching the host and again from `onNewIntent()`. Recognized
`ACTION_VIEW`, `ACTION_SEND`, and `ACTION_SEND_MULTIPLE` intents become queued
resource or sharing events. Unrecognized actions return `NK_ERROR_UNSUPPORTED`.

iOS hosts pass a caller-owned `UIView*` as `native_view` with
`NK_MOBILE_HOST_UIKIT_VIEW`; `platform_context` is reserved and must be zero.
The iOS backend retains the view, emits an initial geometry event, and tracks
bounds, safe-area, and display-scale changes. The view controller remains
responsible for forwarding lifecycle transitions. Metal surfaces, touch and
pointer events, hardware-key events, UIKit text editing, WKWebView, URI
resource dialogs, and UIKit system services are available on iOS.

Container size, display scale, system-bar safe insets, and software-keyboard
inset changes produce `NK_EVENT_MOBILE_HOST_GEOMETRY_CHANGED`. Geometry and
WebView bounds use logical pixels on mobile just as they do on desktop.

`nk_mobile_host_set_drop_enabled()` opts the caller-owned container into mobile
URI and text drops. Android retains any temporary drag permission until the host
is destroyed, allowing the queued resource event to be processed after the
platform callback has returned.

## Window ownership

NativeKit supports multiple independent top-level windows. A new window may
optionally name an existing window as its owner. Utility, borderless, and modal
windows remain top-level native windows; they are not generic child widgets.

Ownership controls native stacking and modality and transfers lifetime:
destroying an owner recursively destroys its owned windows and invalidates their
handles. A modal window must have an owner. Because owners must already exist at
creation time, the ownership graph cannot contain cycles. WebViews remain the
only portable native child surface in the initial API.

Window state is queried as a versioned value and changes are emitted as
`NK_EVENT_WINDOW_STATE_CHANGED`. Minimize, maximize, restore, activation,
fullscreen, attention, and logical-pixel size constraints are explicit
operations; they do not introduce a command or widget hierarchy. Focus and
visibility also have direct boolean queries. State-changing requests are
asynchronous: success means the request was submitted, while the observed state
and its transition event reflect what the window manager or compositor actually
applied. Repeated native notifications that do not change the observed flags do
not produce duplicate state events. On GTK, an attention request is tracked by
`NK_WINDOW_STATE_ATTENTION_REQUESTED` until the window becomes active.

## Application menus

Include `nativekit_menu.h` to build a declarative application menu tree. Menu
and item handles are UI-thread resources owned by NativeKit; labels are copied
as UTF-8, and removing a menu item recursively invalidates its descendants.
Set the process menu with `nk_application_set_menu()`. macOS renders this tree
as `NSApp.mainMenu`; Linux exports it through GTK `GMenu`/`GAction` models so
GNOME, KDE, and other desktop integrations can present the menu when their
shell supports it. GTK application windows retain an in-window menubar when
the desktop shell does not consume the exported menubar. Windows installs the
tree as a native Win32 menu bar on each NativeKit-owned top-level window; the
menu is per-window because Windows has no global desktop menubar. New windows
inherit the installed menu, the root title is ignored, and keyboard shortcuts
use Win32 accelerators. All
supported backends report command activation through
`NK_EVENT_MENU_ITEM_ACTIVATED`; a Quit-role item uses
`NK_EVENT_APPLICATION_QUIT_REQUESTED`. The `NK_CAP_APPLICATION_MENU` bit must
be checked before installation. Other backends retain and validate the model
but return `NK_ERROR_UNSUPPORTED` when native installation is requested.

On macOS, a non-empty menu title creates the first application menu in the
menubar. Root-level items with a standard role are placed in that application
menu; other root-level items remain top-level menus such as File and Edit.
Standard roles invoke their Cocoa convention and still produce the corresponding
NativeKit activation event. A Quit-role item produces a quit-request event
without terminating the process, so the application can decide whether and how
to shut down.

Shortcut modifiers are portable: `NK_MENU_MOD_PRIMARY` maps to Command on
macOS and Control on other desktop backends. Standard roles let a backend use
platform conventions for About, Preferences, editing commands, window
commands, and Quit without exposing native selectors in the public ABI.

Radio items are exclusive among sibling radio items. A shortcut must use a
printable, navigation, function, or keypad key; modifier-only and lock keys are
rejected as invalid menu shortcuts.

## Events and payloads

`nk_poll_event()` returns events in FIFO order. An empty queue is not an error: it
returns `NK_OK` with kind `NK_EVENT_NONE`. Every successfully returned event must
be passed to `nk_event_release()`. The release preserves `struct_size`, allowing
the same structure to be polled again.

Text event payloads use UTF-8 bytes in `data`; `data_size` excludes a trailing NUL
and consumers must not assume one exists. Current payloads are:

| Event | Source | Request | Data |
|---|---|---|---|
| `NK_EVENT_WINDOW_CLOSE` | window | none | empty |
| `NK_EVENT_WINDOW_RESIZE` | window | none | `nk_window_resize_event` |
| `NK_EVENT_WINDOW_SCALE_CHANGED` | window | none | `nk_window_scale_event` |
| `NK_EVENT_WINDOW_STATE_CHANGED` | window | none | `nk_window_state` |
| `NK_EVENT_WEBVIEW_NAVIGATED` | WebView | none | resulting URL |
| `NK_EVENT_WEBVIEW_TITLE_CHANGED` | WebView | none | page title |
| `NK_EVENT_WEBVIEW_MESSAGE` | WebView | none | JSON value or serialization error text |
| `NK_EVENT_WEBVIEW_EVAL_COMPLETE` | WebView | evaluation ID | JSON result or error text |
| `NK_EVENT_WEBVIEW_NAVIGATION_FAILED` | WebView | none | error text; category in `flags` |
| `NK_EVENT_WEBVIEW_PROCESS_TERMINATED` | WebView | none | empty; backend reason in `flags` |
| `NK_EVENT_WEBVIEW_NAVIGATION_REQUEST` | WebView | navigation ID | proposed URL |
| `NK_EVENT_DIALOG_RESOURCES_COMPLETE` | none | dialog ID | `nk_resource_list`; operation in `flags` |
| `NK_EVENT_DIALOG_MESSAGE_COMPLETE` | none | dialog ID | `nk_dialog_message_result`; operation in `flags` |
| `NK_EVENT_DROP_FILES` | window | none | `nk_drop_data` and local paths |
| `NK_EVENT_DROP_TEXT` | window | none | `nk_drop_data` and UTF-8 items |
| `NK_EVENT_CLIPBOARD_TEXT_COMPLETE` | none | clipboard read ID | UTF-8 text or empty |
| `NK_EVENT_CLIPBOARD_FILES_COMPLETE` | none | clipboard read ID | `nk_clipboard_files` and local paths |
| `NK_EVENT_NOTIFICATION_DELIVERED` | none | notification ID | empty |
| `NK_EVENT_NOTIFICATION_ACTIVATED` | none | notification ID | optional platform action identifier |
| `NK_EVENT_NOTIFICATION_DISMISSED` | none | notification ID | empty; platform reason may be in `flags` |
| `NK_EVENT_NOTIFICATION_FAILED` | none | notification ID | diagnostic text |
| `NK_EVENT_MENU_ITEM_ACTIVATED` | menu item | none | `nk_menu_item_activated_event` |
| `NK_EVENT_APPLICATION_QUIT_REQUESTED` | menu item | none | `nk_menu_item_activated_event` |
| `NK_EVENT_MOBILE_HOST_GEOMETRY_CHANGED` | mobile host | none | `nk_mobile_host_geometry` |
| `NK_EVENT_CLIPBOARD_RESOURCES_COMPLETE` | none | clipboard read ID | `nk_resource_list` |
| `NK_EVENT_RESOURCE_OPENED` | mobile host | none | `nk_resource_list` |
| `NK_EVENT_SHARE_RECEIVED` | mobile host | none | `nk_received_share` followed by its resource list and strings |
| `NK_EVENT_RESOURCE_DROP` | mobile host or desktop window | none | `nk_resource_drop` followed by its resource list and optional text |
| `NK_EVENT_RESOURCE_CACHE_READY` | cached resource asset | cache load ID | empty |
| `NK_EVENT_RESOURCE_CACHE_LOAD_FAILED` | cached resource asset | cache load ID | empty; failure in `result` |
| `NK_EVENT_HTTP_HEADERS` | HTTP request | request ID | `nk_http_response` without a buffered body |
| `NK_EVENT_HTTP_DATA_AVAILABLE` | HTTP stream | request ID | empty; pull bytes with `nk_http_stream_read()` |
| `NK_EVENT_HTTP_PROGRESS` | HTTP request | request ID | `nk_http_progress` |
| `NK_EVENT_HTTP_COMPLETE` | HTTP request | request ID | `nk_http_response`; terminal result in `event.result` |
| `NK_EVENT_IO_ACCEPT` | TCP or pipe listener | none | empty; take connections with `nk_tcp_listener_accept()` or `nk_pipe_listener_accept()` |
| `NK_EVENT_IO_CONNECTED` | TCP connection or pipe | none | empty |
| `NK_EVENT_IO_DATA` | TCP connection, pipe or UDP socket | none | empty; pull bytes until `NK_IO_ERROR_WOULD_BLOCK` |
| `NK_EVENT_IO_WRITE_DRAIN` | TCP connection, pipe or UDP socket | none | empty; a refused write can be repeated |
| `NK_EVENT_IO_CLOSED` | TCP connection or pipe | none | empty; how it ended in `event.result` |
| `NK_EVENT_DNS_COMPLETE` | none | request ID | addresses; read them with `nk_dns_event_address()` |
| `NK_EVENT_KEY` | window or graphics surface | none | `nk_key_event` |
| `NK_EVENT_TEXT_INPUT` | window or graphics surface | none | `nk_text_input_event` |
| `NK_EVENT_TEXT_EDIT` | window or graphics surface | none | `nk_text_edit_event` followed by UTF-8 text |
| `NK_EVENT_POINTER_MOVE` | window or graphics surface | none | `nk_pointer_move_event` |
| `NK_EVENT_POINTER_BUTTON` | window or graphics surface | none | `nk_pointer_button_event` |
| `NK_EVENT_POINTER_SCROLL` | window or graphics surface | none | `nk_pointer_scroll_event` |
| `NK_EVENT_POINTER_ENTER` | window or graphics surface | none | empty; `flags` is one on enter and zero on leave |
| `NK_EVENT_TOUCH` | window or graphics surface | none | `nk_touch_event` |
| `NK_EVENT_WINDOW_MOVE` | window | none | `nk_window_move_event` |
| `NK_EVENT_WINDOW_FRAMEBUFFER_RESIZE` | window | none | `nk_window_framebuffer_resize_event` |
| `NK_EVENT_MONITOR_CONNECTED` | monitor | none | empty |
| `NK_EVENT_MONITOR_DISCONNECTED` | invalidated monitor | none | empty |
| `NK_EVENT_DEVICE_ORIENTATION_CHANGED` | global or mobile host | none | `nk_orientation_event` |
| `NK_EVENT_DISPLAY_ORIENTATION_CHANGED` | monitor, window, or mobile host | none | `nk_orientation_event` |
| `NK_EVENT_JOYSTICK_CONNECTED` | joystick | none | empty |
| `NK_EVENT_JOYSTICK_DISCONNECTED` | invalidated joystick | none | empty |
| `NK_EVENT_JOYSTICK_AXIS` | joystick | none | `nk_joystick_axis_event` |
| `NK_EVENT_JOYSTICK_BUTTON` | joystick | none | `nk_joystick_button_event` |
| `NK_EVENT_JOYSTICK_HAT` | joystick | none | `nk_joystick_hat_event` |
| `NK_EVENT_GAMEPAD_AXIS` | mapped joystick | none | `nk_gamepad_axis_event` |
| `NK_EVENT_GAMEPAD_BUTTON` | mapped joystick | none | `nk_gamepad_button_event` |
| `NK_EVENT_SURFACE_READY` | graphics surface | none | empty |
| `NK_EVENT_SURFACE_RESIZE` | graphics surface | none | `nk_surface_resize_event` |
| `NK_EVENT_SURFACE_LOST` | graphics surface | none | empty |
| `NK_EVENT_ACCESSIBILITY_ACTION` | graphics surface | none | `nk_accessibility_action_event` followed by optional UTF-8 value |

A close event is a request: the window remains alive until the application calls
`nk_window_destroy()`.

`NK_EVENT_WEBVIEW_PROCESS_TERMINATED` is terminal for its source WebView. The
backend invalidates that handle before publishing the event, cancels outstanding
operations, and leaves the parent alive so the application can create a replacement.

Keyboard events report a normalized key and the platform scancode separately.
Text input is delivered as Unicode code points and is distinct from physical key
transitions. Pointer coordinates are logical pixels relative to the window
content. Consecutive pointer-move events may be coalesced; key and button
transitions are never coalesced. Windows and macOS release held keys and pointer
buttons with synthetic events when a window loses focus; those releases set
`event.flags` to one. Windows converts client pixels to logical pixels using the
window DPI, while Cocoa reports view points directly.

GTK, Windows, macOS, and iOS route physical key events through their platform
text input services. Dead keys and committed text are reported as Unicode code
points through `NK_EVENT_TEXT_INPUT` for compatibility clients. Windows uses
IMM32, Cocoa implements `NSTextInputClient`, and iOS uses a transparent UIKit
`UITextView` responder for custom-rendered editors.

Custom-rendered editors opt into transactional IME input by calling
`nk_surface_set_text_input_state()` with a bounded UTF-8 window, its absolute
document start and length, the absolute selection, and an optional absolute
composition range, then `nk_surface_set_text_input_active()`. The supplied window
must contain the selection and composition. All positions are Unicode code-point
indices; `NK_TEXT_POSITION_NONE` represents an absent composition.
`NK_EVENT_TEXT_EDIT` reports absolute replacement positions, inserted
UTF-8 text, resulting selection, and resulting composition after each compose,
commit, delete, selection, or finish-composition operation. The client applies
the operation to its text model and publishes the resulting state again. Use
`nk_text_edit_event_text()` to access the event-owned insertion text. This
supports multi-stage IMEs, autocorrection, emoji, and surrounding-text deletion
without exposing Android UTF-16 indices. Committed `NK_EVENT_TEXT_INPUT` remains
the compatibility path for clients that do not publish structured editor state.
On Windows and macOS, pass a NativeKit window handle to these two functions; the
window's client view receives IME composition and committed-text transactions.
Linux, Android, iOS, and Web use graphics-surface handles. On iOS, the surface's
UIKit responder translates touch, indirect-pointer, hardware-key, composition,
selection, deletion, and committed-text callbacks into the same public events.

On iOS, pass the mobile-host handle to `nk_webview_create()`. The WebView is a
caller-owned-host child and uses `WKWebView`; its URL, HTML, history, scripting,
message, title, navigation, and failure events follow the desktop contract.

The state also declares keyboard purpose, capitalization, autocorrection,
multiline behavior, enter-key action, and a logical-pixel caret rectangle. These
are requests to the platform IME, not guarantees about the keyboard UI.

## Plugins, services, and binary payloads

Include `nativekit_plugin.h` to load plugins into a NativeKit runtime. A plugin
is described by `nk_plugin_descriptor`, whose `id` is a stable namespaced string
and whose `create`/`destroy` callbacks own one instance. `nk_plugin_register()`
runs `create` on the application executor with a versioned `nk_plugin_host`
function table, and every instance is bound to the runtime generation that
created it. `nk_plugin_unregister()` destroys one instance; `nk_shutdown()`
destroys all of them before the runtime, its handles, and its event queue
disappear.

Plugins publish services with numeric identifiers scoped to their instance.
`nk_plugin_service_register()` declares the executor that runs its invoke
callback, and `nk_plugin_call()` addresses `(instance, service, method)` by
number. Calls are asynchronous: they never run plugin code on the caller's
thread, so any native thread may use them. Every successful call produces
exactly one `NK_EVENT_PLUGIN_COMPLETE` event. A service may return
`NK_PLUGIN_PENDING` and later call `nk_plugin_complete()` from an OS callback or
worker thread; duplicate, late, mismatched, and stale completions are rejected,
and outstanding requests are canceled during instance/runtime shutdown.
`nk_plugin_emit()` delivers unsolicited `NK_EVENT_PLUGIN_EVENT` notifications
from any thread.

Payloads cross the plugin ABI as bounded byte spans. NativeKit does not interpret
them and has no JSON, object, or variant model, so generated bindings can lay
typed fixed-layout records over the bytes. `NK_PLUGIN_PAYLOAD_MAX` (64 KiB) caps
inline control traffic; operations that move camera frames, video, render
output, or shared buffers return a NativeKit handle such as `nk_graphics_image`
instead of a payload. Use `nk_plugin_event_query()` to decode either plugin
event into an `nk_plugin_event_view`; its borrowed payload stays valid only until
`nk_event_release()`.

## Dynamic libraries

Include `nativekit_library.h` for explicit loading of a local dynamic library.
NativeKit does not scan application directories or load arbitrary files on its
own. Pass an absolute `file://` URI in an `nk_resource` to
`nk_library_open()`, resolve exported symbols with `nk_library_symbol()`, and
release the generation-checked `nk_library` handle with `nk_library_close()`.
The library remains loaded until it is closed or the runtime shuts down.

This capability is advertised by `NK_CAP_DYNAMIC_LIBRARY` on Windows, Linux,
macOS, Android, and iOS. Android loads libraries that are accessible to the
application sandbox. iOS accepts only the executable inside an embedded,
code-signed `.framework` bundle; standalone or downloaded `.dylib` files are
rejected. Web builds report the capability as unavailable. Library creation,
symbol lookup, and close follow the application-executor affinity of NativeKit
resource creation.

## Custom-surface accessibility

Include `nativekit_accessibility.h` when a graphics surface renders interactive
content that native accessibility services cannot inspect directly. Each virtual
node has a stable positive ID, parent ID, sibling order, role, state, supported
actions, logical bounds, label, value, and optional numeric range. ID zero names
the host root and is never a client node.

`nk_surface_accessibility_update()` is the preferred update path. It copies all
input and atomically applies node upserts, recursive removals, and an
optional focus change. Parents must already exist or occur before their children
in the update array. One batch crosses the Android bridge once and generates one
content-change notification. The single-node functions remain useful for small
or infrequent changes.

Text values may be bounded windows of a larger document. `text_start`,
`document_length`, and selection fields are absolute Unicode code-point positions;
the window must contain any supplied selection. Visible character or text-run
rectangles can be supplied with `nk_surface_accessibility_set_text_ranges()`.
Ranges are ordered, non-overlapping, and expressed in surface-local logical
coordinates.

Android projects the tree as virtual accessibility nodes, performs hover hit
testing for touch exploration, converts code-point positions to Android UTF-16,
and exposes visible text geometry on demand. Requested operations return as
`NK_EVENT_ACCESSIBILITY_ACTION`; the client remains authoritative and publishes
the resulting semantic state. Use `nk_accessibility_action_event_value()` for
event-owned replacement text. Movement actions identify character, word, line,
paragraph, or page granularity.

iOS projects the tree as `UIAccessibilityElement` objects inside the Metal
surface's accessibility container. VoiceOver focus, activation, adjustment,
scrolling, custom actions, and value editing produce the same
`NK_EVENT_ACCESSIBILITY_ACTION` payloads. Bounds are converted from surface
logical pixels to screen coordinates, and `nk_surface_accessibility_set_focus()`
posts the corresponding UIKit accessibility focus notification.

macOS projects the tree as `NSAccessibilityElement` objects inside the Metal
surface's accessibility container. Cocoa focus, activation, value, selection,
adjustment, scrolling, and custom actions produce the same
`NK_EVENT_ACCESSIBILITY_ACTION` payloads. Bounds and text-range geometry are
converted from surface logical pixels to screen coordinates.

Linux/GTK projects the tree as ATK objects beneath the custom `GtkGLArea`
accessible. ATK actions, component geometry, text selections, and ranged
values are translated into the shared NativeKit accessibility action event.
The adapter is consumed by AT-SPI screen readers such as Orca.

Web mirrors the tree into an accessible DOM overlay positioned over the canvas.
The browser exposes the corresponding ARIA roles, names, states, values,
collection metadata, and logical bounds to browser accessibility services.
DOM focus, activation, keyboard adjustments, text edits, and selections are
routed back as the shared `NK_EVENT_ACCESSIBILITY_ACTION` event. The overlay is
transparent and pointer-through, so the canvas remains the input surface; text
range geometry is retained as DOM metadata for host integrations that need it.

Cursor resources may be standard platform shapes or copied RGBA8 images.
Destroying a cursor handle does not invalidate a cursor already selected by a
window. Windows supports normal, hidden, and captured pointer modes; disabled
relative-pointer mode and raw motion are reported as unsupported. macOS supports
normal, hidden, captured, and disabled modes through Cocoa and CoreGraphics, but
does not report raw motion. GTK supports normal, hidden, and captured pointer
modes. Disabled relative-pointer mode and raw motion are reported as unsupported
because GTK 3 cannot provide consistent behavior across X11 and Wayland.

On GTK, the selected window cursor expresses client intent. In normal mode,
custom decoration hover temporarily takes precedence; hidden and captured modes
retain client ownership. Leaving the window clears decoration ownership. Re-entry
and native grab completion reconcile pointer position and publish a pointer move
so client hover state can recover without another physical mouse movement.
Returning to normal mode and changing window geometry or decoration regions also
recompute the effective cursor, rather than relying on the client to resend an
unchanged cursor selection.

Window content sizes use logical pixels while framebuffer sizes use device
pixels. Content scale is available per axis. Move, logical resize, and
framebuffer resize events are coalesced independently. Global position and frame
extents are unavailable on Wayland and return `NK_ERROR_UNSUPPORTED`.

GTK windows support runtime resizability, decorations, keep-above behavior,
opacity, pointer passthrough, aspect-ratio constraints, and hover queries.

## Monitors and fullscreen

Monitor handles remain stable while their GDK monitor is connected. A
disconnect event carries the handle that has just been invalidated. Geometry
and work areas use logical screen coordinates; current video-mode dimensions
use device pixels and refresh rates use hertz. GTK 3 exposes only the current
compositor mode, so mode enumeration currently returns one entry and exclusive
mode switching is not supported.

`nk_window_set_fullscreen_monitor()` requests borderless fullscreen on a
specific monitor. Passing `NK_INVALID_HANDLE` leaves fullscreen and lets the
window manager restore the previous windowed placement.

`nk_monitor_get_orientation()` reports the best-known presentation orientation
for that display. A backend may return `NK_ORIENTATION_UNKNOWN` when its
compositor does not expose rotation.

## System information and application paths

`nk_system_get_info()` reports a stable NativeKit platform enum, native
endianness, and whether the platform is mobile. The string query uses the same
size-including-NUL convention as directory queries. Device vendor and model
are privacy-safe values: unsupported or unavailable values are empty, and
NativeKit never exposes serial numbers, MAC addresses, advertising IDs, or
other persistent hardware identifiers.

`nk_init_options` accepts an optional application ID and name. The ID is
sanitized for use as a path component. The legacy `DATA`, `CONFIG`, and
`CACHE` directory values retain their existing meanings; the new
`APPLICATION_STORAGE` value is application-specific and requires a configured
ID. `APPLICATION` is returned only when the installation or bundle is backed
by a real directory. `FONTS` is supported where a meaningful path-backed system
font directory exists, including Android's `/system/fonts`; iOS and Web
applications should bundle their own fonts or use a future font-matching API.

`nk_system_keep_awake_acquire()` returns an independent lease. The display is
kept awake while at least one lease remains, and releasing one lease never
releases another. All leases are dropped by `nk_shutdown()`. The lease does
not prevent explicit user locking and mobile implementations are effective
only while their host is active and visible.

`nk_system_get_orientation()` separates physical device posture from display
presentation orientation. Device and display orientation events use the same
`nk_orientation_event` payload and suppress unchanged values; orientation
locking is intentionally a separate future API.

On Web, `nk_system_request_device_orientation()` requests the browser's
device-sensor permission. The call returns a request ID and completes with
`NK_EVENT_DEVICE_ORIENTATION_PERMISSION_COMPLETE`; the event result is
`NK_OK` after the listener is installed or an error when the browser denies or
cannot provide the sensor. The request must be made from a browser user
activation when the browser requires one. Device orientation remains
`NK_ORIENTATION_UNKNOWN` until a usable sensor event arrives.

On Web, display orientation uses the browser Screen Orientation API and is
reported only when `screen.orientation` is available. The Web backend does not
claim physical orientation unless the browser exposes the Device Orientation
API; when exposed, `NK_CAP_DEVICE_ORIENTATION` is advertised as an optional
capability. Display-orientation changes are observed from the active NativeKit
canvas and are delivered through the normal coalesced event queue.

On Web, `nk_system_locale()` uses `navigator.language` (falling back to the
first `navigator.languages` value). `nk_system_get_appearance()` uses
`prefers-color-scheme` and reports forced-colors mode as high contrast. It also
recognizes `prefers-contrast: more` as high contrast. These queries
return `NK_ERROR_UNSUPPORTED` when the browser API is unavailable.

Web keep-awake leases use Screen Wake Lock. Acquiring a lease starts the
browser's asynchronous request and returns once that request has been
submitted; the request is retried when the document becomes visible. Browser
policy may reject or revoke the lock, so callers must treat the capability as
best-effort and still handle device or browser locking normally. Releasing the
last lease releases the current wake-lock sentinel.

## Linux joysticks

Include `nativekit_joystick.h` for raw joystick access. The GTK/Linux backend
discovers evdev devices under `/dev/input`, tracks hotplug with inotify, and
exposes generation-checked handles through `nk_joystick_list()`. Connection and
removal produce `NK_EVENT_JOYSTICK_CONNECTED` and
`NK_EVENT_JOYSTICK_DISCONNECTED`.

The axes, buttons, and hats calls return current raw state. Axes are normalized
to `[-1, 1]`, and hats use the `NK_JOYSTICK_HAT_*` bit flags. Name and
SDL-compatible GUID queries use the usual two-call buffer-size pattern.
Controller mappings and standardized gamepad names are intentionally separate
from this transport layer.

If the evdev reader falls behind, Linux reports `SYN_DROPPED`; NativeKit ignores
the incomplete packet and resynchronizes all axes, buttons, and hats from kernel
state at the next report boundary. `nk_joystick_get_diagnostics()` exposes the
first transport warning observed since initialization, including missing
`/dev/input`, device permission failures, and unavailable hotplug monitoring.

## Standard gamepads

Include `nativekit_gamepad.h` to translate a raw joystick into the conventional
A/B/X/Y, shoulder, stick, trigger, and D-pad layout. NativeKit matches
SDL-compatible joystick GUIDs against SDL/GLFW controller mapping strings.
`nk_gamepad_add_mapping()` installs or replaces a mapping for the current
process; application mappings take precedence over the small built-in set.

Use `nk_gamepad_is_mapped()` before requesting the mapped name or state. The
mapping parser supports button, axis, half-axis, inverted-axis, and hat inputs.
Unmapped devices return `NK_ERROR_UNSUPPORTED` from name and state queries.

`nk_gamepad_add_mappings()` ingests a newline-separated SDL database atomically,
skipping comments, blank lines, and mappings for other platforms. Later entries
for the same GUID take precedence. `nk_gamepad_get_mapping_source()` reports
whether the active entry came from NativeKit's built-in database or an
application update.

NativeKit ships a compact Linux subset of the community-maintained
SDL_GameControllerDB. The complete pinned source and zlib license are retained
under `vendor/SDL_GameControllerDB`; `scripts/update_gamepad_db.py` refreshes the
snapshot and generated table reproducibly. Applications can query the exact
40-character upstream revision with
`nk_gamepad_get_builtin_database_revision()`.

Raw input changes produce `NK_EVENT_JOYSTICK_AXIS`, `BUTTON`, and `HAT` events.
Mapped devices additionally produce canonical `NK_EVENT_GAMEPAD_AXIS` and
`BUTTON` events after each complete evdev report. Axis events for the same
device and axis coalesce when adjacent; button and hat ordering is preserved.
Input delivery is independent of GTK window focus.

`nk_gamepad_set_options()` configures radial stick dead zones, trigger dead
zones, and optional `[0, 1]` trigger output. The same normalization applies to
state queries and generated gamepad events.

## Sensors

Include `nativekit_sensor.h` for raw physical sensors. `nk_sensor_list()` returns
generation-checked sensor handles; query each handle with `nk_sensor_get_info()`
and start it with `nk_sensor_start()`. Samples use the documented device-local
right-handed space (+X right, +Y toward the top edge, +Z toward the user),
NativeKit monotonic nanoseconds, and SI units: m/s², radians/sec, microtesla,
or normalized x/y/z/w quaternions. `NK_EVENT_SENSOR_UPDATE` carries a fixed
`nk_sensor_sample`, and updates coalesce by sensor handle. The latest sample is
still available through `nk_sensor_get_latest()` after coalescing.

Raw sensors are intentionally independent from `nk_system_get_orientation()`.
Motion permission is requested with `nk_sensor_request_permission()` and
completes through `NK_EVENT_SENSOR_PERMISSION_COMPLETE`; browser requests must
be made from a user activation and secure context. An iOS host must declare
`NSMotionUsageDescription` in its application Info.plist.

## Haptics and gamepad rumble

Include `nativekit_haptics.h` for the single system vibration output. A new
`nk_haptic_vibrate()` replaces the previous effect; `duration_ms` is the total
duration, `period_ms` is a best-effort pulse period, and `intensity` is in
`[0, 1]`. Backends may approximate unsupported waveform details and return
`NK_ERROR_UNSUPPORTED` when no system facility exists. Shutdown and mobile
backgrounding stop active system haptics.

`nk_gamepad_rumble()` and `nk_gamepad_stop_rumble()` live in
`nativekit_gamepad.h` and use the existing mapped `nk_joystick` handle. Motor
intensities are normalized to `[0, 1]`; each new effect replaces the prior one
and disconnect or shutdown stops it. `NK_CAP_GAMEPAD_RUMBLE` describes a
backend path, while a specific controller or browser actuator may still report
`NK_ERROR_UNSUPPORTED`.

Windows windows accept touch and pen contacts when the OS reports them through
WM_POINTER. macOS reports direct-touch contacts and tablet stylus events where
available. Android graphics surfaces accept multi-touch, stylus, mouse, hardware-keyboard,
IME text, and game-controller input. Touch contacts use gesture-scoped pointer
IDs and report logical coordinates, pressure, tool type, and two-dimensional
tilt. Mouse input uses the existing pointer events. Android controllers are
registered as NativeKit joystick resources, so raw joystick and normalized
gamepad events use generation-safe joystick handles as their source rather than
transient Android device IDs. Key and pointer state queries accept an Android
graphics-surface handle.

Web controllers are sourced from the browser Gamepad API. Standard-mapped
controllers expose the canonical NativeKit gamepad layout; non-standard
controllers remain available through the raw joystick arrays and do not claim a
NativeKit mapping. Browsers may hide controller state until the page has user
interaction, so applications should treat an empty enumeration as a normal
runtime result.

## Graphics surfaces

Graphics surfaces are separate resources attached to NativeKit-owned windows or
mobile hosts. The GTK backend implements OpenGL and OpenGL ES surfaces with
`GtkGLArea`. Android implements OpenGL ES 2.0 and 3.0 with a child `SurfaceView`
and EGL window surface. Its logical bounds are converted to device pixels and
reported alongside framebuffer dimensions in `NK_EVENT_SURFACE_RESIZE`.
For manual rendering, applications call `nk_surface_make_current()`, render, and
then call `nk_surface_present()`. Applications that install
`nk_surface_set_frame_callback()` receive UI-thread callbacks at the backend's
frame cadence while the framebuffer is current; NativeKit
presents the frame after each callback returns, so the callback must not call
`nk_surface_present()` recursively. The callback's dimensions are the framebuffer
that is ready for that draw, which keeps rendering synchronized with live resize.

Frame callbacks are continuous by default, which is what game loops expect.
`nk_surface_set_frame_mode()` with `NK_SURFACE_FRAME_ON_DEMAND` switches a
surface to request-driven rendering: the backend then invokes the callback only
while a frame is pending and stops scheduling work while the surface is idle.
`nk_surface_request_frame()` records that frame from the platform executor, and
repeated calls before the next frame coalesce into one callback. A callback that
requests another frame from inside itself keeps an animation running, so
animations, resize handling, and UI state changes decide when to draw instead of
forcing permanent rendering. Native callbacks on other threads route through
`nk_dispatch_to_app()` first.

`nk_surface_set_frame_overlap()` lets the backend draw a frame while it shows the
one before. A heavy animation can then show more frames per second, each up to a
refresh later, so turn it on for that animation only. It is a hint: only GTK
schedules frames this way, and other backends ignore it.

Manual rendering may use explicit frame transactions instead of the
prepare/render/present trio. `nk_surface_acquire_frame()` opens one frame,
returns a token, and fills an `nk_surface_frame_target` that stays immutable for
that token, so a renderer can draw against a stable snapshot even if the surface
is resized meanwhile. `nk_surface_present_frame()` presents and closes the
frame; `nk_surface_cancel_frame()` closes it without presenting, which is how a
failed or empty frame releases the surface. Tokens are single-use and bound to
their surface: a token that already ended, or whose surface was destroyed, is
rejected with `NK_ERROR_INVALID_HANDLE`, and only one frame may be open per
surface. Acquisition and presentation run on the platform executor, while the
draw step is the part that will move to `NK_EXECUTOR_RENDER`.
On iOS, the callback cadence is driven by `CADisplayLink` on the main run loop
while the attached host is active and visible.
On Android, the cadence is driven by `Choreographer` on the UI thread for
OpenGL ES surfaces. Vulkan surfaces remain manual because NativeKit does not
own their command submission or presentation path.
GTK owns the final framebuffer composition, so manual presentation schedules a
`GtkGLArea` render instead of directly swapping a caller-owned native surface.
Contexts can reuse another surface's GTK context; the shared source must outlive
its dependents. Procedure lookup resolves both core and extension entry points
for the current GL implementation.

On Android, `NK_EVENT_SURFACE_LOST` is emitted when a platform surface becomes
unavailable and `NK_EVENT_SURFACE_READY` is emitted when it is created again.
The EGL context remains owned by the NativeKit surface while its window surface
is temporarily absent. Rendering calls return `NK_ERROR_INVALID_REQUEST` until
a new ready event arrives.

On iOS, a Metal surface attaches a `CAMetalLayer` to the caller-owned `UIView`.
Its frame target exposes borrowed Metal device, command-queue, drawable, and
optional depth/stencil tokens through `nk_surface_get_frame_target()`. Host
geometry and content-scale changes resize the layer and invalidate the current
frame. Leaving the active mobile lifecycle emits `NK_EVENT_SURFACE_LOST`; the
next successfully acquired drawable emits `NK_EVENT_SURFACE_READY`.

## Vulkan surfaces

Include `nativekit_vulkan.h` for Vulkan presentation. NativeKit loads
`libvulkan.so.1` at runtime, so neither the Vulkan SDK nor loader is a build-time
dependency. Given a window, the extension query returns `VK_KHR_surface` plus
the active GTK display extension: `VK_KHR_xlib_surface` or
`VK_KHR_wayland_surface`.

`nk_vulkan_create_surface()` accepts a `VkInstance` cast to `void *` and returns
the bits of a `VkSurfaceKHR`. On Android, first create an
`NK_GRAPHICS_VULKAN` child surface and wait for `NK_EVENT_SURFACE_READY`; pass
that handle instead of the mobile-host handle. Destroy the `VkSurfaceKHR` after
`NK_EVENT_SURFACE_LOST` and create a replacement after the next ready event.
The application owns each Vulkan surface and must call
`nk_vulkan_destroy_surface()` before destroying its Vulkan instance. Both calls
accept an optional `VkAllocationCallbacks` pointer and require the relevant
instance extensions to have been enabled.

A WebView created with `NK_WEBVIEW_NAVIGATION_POLICY` pauses each navigation
proposal exposed by the native backend and emits
`NK_EVENT_WEBVIEW_NAVIGATION_REQUEST`. Resolve it once with
`nk_webview_navigation_decide()`. Destroying the WebView cancels its
pending requests. When the event queue is full, navigation is allowed so the
native engine cannot be left indefinitely suspended. WebView2 has no navigation
deferral API, so its Windows backend cancels and replays an allowed URL; replayed
form submissions therefore become ordinary URL navigations.

WebView evaluation results and page messages use compact UTF-8 JSON on every
backend. JSON strings retain their quotes. Numbers, booleans, arrays, objects,
and `null` preserve their JSON types. Values that JSON cannot represent complete
with a failing event result when the native engine exposes the serialization
failure.

WebView history is explicit. `nk_webview_can_go_back()` and
`nk_webview_can_go_forward()` query the current native history, while the
matching navigation calls, `nk_webview_reload()`, and `nk_webview_stop()` submit
native loading commands. A newly created WebView has no back or forward entry.
On asynchronously created backends, history queries return false before the
ready event and history commands may report unsupported until readiness.

Android hosts can connect either legacy or predictive system-back callbacks to
`NativeKitHost.handleBack(webView)`. It returns true only when that WebView had a
back entry and navigation was submitted; otherwise the Activity remains
responsible for its normal back behavior. NativeKit never guesses which of
several child WebViews should receive back navigation.

On Android, shell URL and clipboard operations use the `Context` of an attached
mobile host. Text clipboard reads retain the cross-platform asynchronous event
contract even though Android provides the value synchronously.

Android directory queries return app-scoped storage: home, config, and data map
to the app files directory; cache and temporary storage map to the cache
directory; documents and downloads use their app-specific external directories.
Desktop is unsupported. Locale and appearance follow the attached host's current
configuration, including per-app locale and day/night changes.

iOS directory queries use the application sandbox: home, documents, cache,
configuration, data, and temporary storage are available, while desktop and
downloads have no meaningful iOS equivalent. URI and file shell requests are
submitted through `UIApplication`; revealing a file uses the installed document
handler because iOS has no user-visible containing-folder browser. Clipboard
reads still complete through the asynchronous NativeKit event model even though
`UIPasteboard` provides the value synchronously. Appearance uses the attached
host view's trait collection and iOS's darker-system-colors accessibility setting.

Incoming Android resources retain their `content://` URI identity. Decode
individual resources in either incoming event with `nk_resource_event_item()`;
do not treat the URI as a filesystem path. A share may contain zero or more
resources plus optional UTF-8 text and subject, available through
`nk_share_event_text()` and `nk_share_event_subject()`. Missing optional strings
are returned as empty strings. URI grant flags describe the access conveyed by
the Intent, and streams are opened through `nk_resource_open()`.

Every successfully started WebView evaluation has exactly one terminal event.
Destroying its WebView, directly or through parent-window destruction, completes
the request with `NK_ERROR_INVALID_REQUEST`. Native callbacks arriving after
that cancellation are ignored. Terminal request events may temporarily exceed
the configured event-queue capacity so they cannot be lost behind ordinary
notifications.

Each successful `nk_init()` starts a distinct internal runtime generation.
Asynchronous platform contexts capture that generation, and callbacks from an
earlier generation are discarded after shutdown or reinitialization. Runtime
generations are internal and do not alter the public handle or request-ID ABI.

Consecutive pending resize events for the same window are coalesced. Events of
other kinds preserve their position relative to resize events.

## Native child views

`nativekit_view.h` hosts native content inside a NativeKit window on backends
that advertise `NK_CAP_NATIVE_VIEW`. A view is the general form of the native
children a window already hosts, such as a WebView: NativeKit owns the view's
lifecycle and placement, and the application owns the content through the
borrowed platform handle returned by `nk_view_get_native()`.

Geometry, visibility, and clipping are pending state. `nk_view_set_bounds()`,
`nk_view_set_visible()`, and `nk_view_set_clip()` only record changes;
`nk_view_commit_parent()` publishes all pending changes for the parent's child
set atomically. `nk_view_commit()` remains a compatibility entry point that
commits the whole sibling set. `nk_view_get_bounds()` reports the committed
rectangle, so a caller can tell what the platform has actually been told.

An enabled clip constrains the rectangle a view may occupy to the intersection
of its bounds and the clip rectangle, both in the parent's logical coordinates.
A view that straddles its ancestor's clip boundary is therefore constrained
rather than drawn outside it, and a fully clipped view is hidden. Destroying a
window destroys its views; destroying a view detaches it without destroying the
application's native content.

## Capability queries

`nk_get_capabilities()` describes the compiled backend. Callers must still handle
runtime failures—for example, a Linux build can include GTK support but be unable
to connect to a display.

## Time and event waits

`nativekit_time.h` exposes monotonic nanosecond and floating-point second clocks;
their unspecified epoch is stable for the process and does not depend on
`nk_init()`. Use differences between readings rather than interpreting them as
wall-clock timestamps.

`nk_wait_events()` blocks the UI thread until NativeKit queues an event or
another thread calls `nk_wake_events()`. The timeout variant uses a monotonic
deadline and returns `NK_OK` on either an event, explicit wake, or timeout; call
`nk_poll_event()` afterwards to distinguish an event from an empty wake. GTK is
pumped in bounded blocking slices, and already-queued events return immediately.

## Trace sink

`nativekit_trace.h` lets a host that records a timeline (a profiler, Tracy, ETW)
see the work that decides how fast an application reacts to input. The host
installs an `nk_trace_sink`, a table of C callbacks, with `nk_set_trace_sink()`;
NativeKit keeps no clock, buffer or file of its own for these marks and depends
on no host. The sink receives:

- zones, as `zone_begin(location)` and `zone_end()` pairs on the calling thread:
  `nk.wait` around each wait for events and `nk.frame` around each drawn
  surface frame. Each `nk_trace_location` is static, so a sink can key a
  location by its address and describe it once;
- instants, as `event(kind, os_time_ns, a, b)`, one per pointer move, pointer
  button or key the UI thread takes off the platform queue. `a` and `b` are the
  screen position in physical pixels, or the platform key code and 1 for
  pressed or 0 for released. `os_time_ns` is when the OS stamped the input, on
  the clock of `nk_time_now_ns()`, or 0 when unknown.

A second instant follows each of those when the application takes the event from
the queue: `NK_TRACE_EVENT_POLLED_MOVE`, `_BUTTON` and `_KEY`, sent by
`nk_poll_event()`, with the same `os_time_ns`. Their difference from the first is
the time an input waited in NativeKit's queue and behind the work done before the
poll. A pointer move that the queue merged into a newer one carries the stamp of
the oldest input it stands for, so it reports the age of the oldest input not yet
delivered. Backends set `QueuedEvent::os_time_ns` when they queue an input.

`nk_poll_event()` also sends `NK_TRACE_EVENT_POLLED_WINDOW_RESIZE` and `_SURFACE_RESIZE` when it hands the application a
resize, with the new width and height; these carry no OS stamp.

GTK's input stamp is coarse: milliseconds, rebuilt from the 32-bit GDK event
time against the monotonic clock. Use it to find delays of tens of milliseconds,
not to time single frames.

On Windows a message carries only `GetMessageTime()`, which counts milliseconds
on the system tick (15.6 ms; `timeBeginPeriod` does not refine it). While a
trace is active NativeKit therefore installs low-level mouse and keyboard hooks
(`WH_MOUSE_LL`, `WH_KEYBOARD_LL`) on a thread of their own, from the first time
`nk_poll_event()` or a wait for events reads the platform queue, and removes
them when the trace stops. The system calls them as it takes each input, before
the input reaches a queue, and the thread stamps it with the steady clock,
within tens of microseconds. The UI thread finds the stamp for a pointer move,
button or key by the tick time the hook and the message share and by the
button or scan code, preferring the stamp at the message's position (the hook
sees the cursor before it is clipped, and a window that is not per-monitor DPI
aware gets scaled coordinates). The stamp is when the system took the input,
not when the device sent it; USB polling and the driver come before.

Some input falls back to the tick: a move the system made up (after a window
moved, or `SetCursorPos`), mouse messages promoted from touch and pen, and
input that arrives while the hooks are gone. Every input on the desktop passes
through the hooks, so a traced process stopped in a debugger delays all input
until Windows times the hook out, and Windows then removes the hook without
notice. NativeKit notices when a button or key arrives that no hook saw, and
reinstalls the hooks, at most once a second. Within one tick a key or button
meant for another application can lend its stamp to the same transition in
this one. Setting `NK_INPUT_STAMP_HOOK=0` turns the hooks off.

The sink's optional `enabled` pointer is a switch the host owns. While it reads
zero, a trace point costs one load and calls nothing; with no sink it costs the
same. Callbacks may run on any thread and must not call back into NativeKit.
`nk_set_trace_sink()` may be called before `nk_init()`, and the sink must stay
valid while a trace point can still reach it. Configuring with `-DNK_TRACE=OFF`
removes the trace points. The header is for native hosts and is not part of the
generated language bindings.

Without a host sink, setting `NK_LATENCY_TRACE` to a file path makes NativeKit
write waits, frames and input as text lines (`<kind> <ticks> <a> <b>`, with the
clock named on the first line), for measuring without a host that records a
timeline. Trace points exist on Windows and GTK; the other backends are listed
in `platform-parity.md`.

## Shell and system strings

Shell operations submit work to the desktop on the UI thread. Reveal first uses
the freedesktop file-manager interface and falls back to opening the containing
directory when that interface is unavailable.

On iOS, shell operations submit URL and file requests to `UIApplication` on the
UI thread. A file reveal is the platform-specific equivalent of opening the
file with its registered document handler; iOS does not expose a Finder-like
filesystem browser.

On Web, `nk_shell_open_url()` and `nk_shell_open_resource()` use the browser's
URL navigation or new-window facilities. Local-path shell operations remain
unavailable because a browser does not expose process-local paths. Appearance
queries use `prefers-color-scheme` and `forced-colors` media features.

Standard directories and locale queries are initialization-independent and may
be called from any thread. They use a two-call buffer convention: query the size
including NUL, allocate, then call again. A short buffer is never partially filled.

## Clipboard and drops

Clipboard writes copy their input synchronously. Reads remain asynchronous because
the selection owner may be another process, particularly under Wayland. File-list
results use `nk_clipboard_files` followed by NUL-terminated UTF-8 paths and are
decoded with `nk_clipboard_event_file()`.

Resource clipboard operations preserve URI identity. Desktop backends use the
native URI-list clipboard format (and retain local `file:` URIs); the browser
uses the browser clipboard permission and a newline-separated URI list. Resource
reads complete with `NK_EVENT_CLIPBOARD_RESOURCES_COMPLETE` and are decoded with
`nk_resource_event_item()`.

Desktop windows opt into drops explicitly. Drop event data starts with `nk_drop_data`,
including logical window coordinates, followed by strings decoded through
`nk_drop_event_item()`. File drops retain their existing path event and also
produce `NK_EVENT_RESOURCE_DROP`, whose URI items are decoded with
`nk_resource_event_item()`. The browser maps dropped files to temporary object
URLs and external URI lists to the same resource event; call
`nk_window_set_drop_enabled()` before accepting browser drops.

iOS clipboard text and local file URLs use `UIPasteboard`. Clipboard file reads
return local paths through the same `nk_clipboard_files` payload; drag/drop is a
separate deferred capability because host view drop routing is not yet exposed.

## Dialog results

Dialogs never run a nested blocking loop. Starting one returns a request ID.
Resource and message dialogs complete through
`NK_EVENT_DIALOG_RESOURCES_COMPLETE` and `NK_EVENT_DIALOG_MESSAGE_COMPLETE`.
An event kind therefore always determines exactly one payload schema. Resource
results use `nk_resource_list` and `nk_resource_event_item()`; cancellation is a
successful completion with `accepted == 0`.

Android uses the Storage Access Framework for open, save, and directory dialogs.
Resource variants complete with `NK_EVENT_DIALOG_RESOURCES_COMPLETE` and return
the original `content:` URI and access flags through `nk_resource_event_item()`.

 iOS uses `UIDocumentPickerViewController` for resource open, save, and directory
dialogs, retaining security-scoped access for returned file URLs while the
NativeKit runtime is alive. Resource variants preserve provider URI identity.
Message dialogs use `UIAlertController` and return `NK_MESSAGE_RESULT_NONE` when
cancelled.

Web resource dialogs use the File System Access API where available and fall
back to an HTML file input for open operations. Open selections are represented
by temporary `blob:` URIs and should be read with `nk_resource_load_async()`.
Save selections complete with an opaque `nativekit-file-handle://` URI whose
browser handle remains retained while the NativeKit runtime is alive. Directory
selections similarly retain a `nativekit-directory-handle://` URI; browsers do
not expose a filesystem path. Browser picker cancellation is a successful
completion with `accepted == 0`. The picker must be started from a browser user
activation.

## HTTP networking

Include `nativekit_net.h` to use the asynchronous HTTP API. The API is always
part of the NativeKit library, but its implementation is an optional runtime
capability. Query `NK_CAP_HTTP_CLIENT` before creating a client. `nk_http_client`
owns copied session configuration;
each `nk_http_request()` returns a 64-bit request ID and optionally a
generation-checked streaming handle. Requests never invoke application
callbacks from transport threads.

Buffered requests place the response body in the terminal
`NK_EVENT_HTTP_COMPLETE` payload and enforce `max_response_size`. Streaming
requests announce readable bytes with `NK_EVENT_HTTP_DATA_AVAILABLE`; callers
pull them with `nk_http_stream_read()` until `NK_HTTP_STREAM_COMPLETE` or
`NK_HTTP_STREAM_FAILED`. `NK_EVENT_HTTP_HEADERS` exposes final metadata before
completion when available, and `NK_EVENT_HTTP_PROGRESS` carries coalesced
transfer counters.

HTTP status codes, including 4xx and 5xx responses, are valid responses. DNS,
connection, TLS, timeout, cancellation, protocol, proxy, redirect, and size
failures are reported through the `NK_HTTP_ERROR_*` result values. HTTPS and
certificate verification are enabled by default; plain HTTP and HTTPS-to-HTTP
redirects require explicit client flags. Cookie and cache policies are
explicit, and persistent storage is not part of this API.

Platform transports are private: Android uses `HttpsURLConnection`, Apple uses
shared `NSURLSession`, Windows uses WinHTTP, Linux uses libcurl when enabled,
and Web/WASM uses Fetch. If a transport is unavailable, HTTP calls return
`NK_ERROR_UNSUPPORTED` and the corresponding capability bits are not reported.
Query `NK_CAP_HTTP_STREAMING` before using streaming requests.

### Secure WebSocket clients

`NK_TRANSPORT_SECURE` (wss://) uses the platform's TLS and certificate trust:
Windows uses WinHTTP's WebSocket client, Apple platforms use
`NSURLSessionWebSocketTask`, Android uses a `javax.net.ssl` socket with
NativeKit's own WebSocket framing, Linux uses libcurl for the TLS connection
with NativeKit's framing, and Web/WASM uses the browser's `WebSocket`. Linux
loads libcurl when it is first needed and honors `SSL_CERT_FILE` and
`SSL_CERT_DIR`. When the platform provides no TLS client,
`nk_transport_query_capabilities()` omits `NK_TRANSPORT_CAP_SECURE_CLIENT` and
`nk_transport_connect()` with `NK_TRANSPORT_SECURE` returns
`NK_ERROR_UNSUPPORTED`.

## Sockets, local pipes and host names

`nativekit_io.h` has TCP, UDP, Unix domain sockets or Windows named pipes, and
name resolution, on NativeKit's I/O thread. Query `NK_CAP_ASYNC_IO` first; Web
does not report it. The functions can be called from any thread and do not
wait for the network.

Events announce that something can be done, and functions do it. After
`NK_EVENT_IO_DATA`, read until `NK_IO_ERROR_WOULD_BLOCK`: the next bytes are
announced only then. A connection buffers up to `read_high_water_bytes` and
then leaves data in the kernel, which slows its peer down. A write is taken
whole or, while `write_high_water_bytes` wait to be sent, refused with
`NK_IO_ERROR_WOULD_BLOCK`; `NK_EVENT_IO_WRITE_DRAIN` then says when to repeat
it. A handle stays valid after `NK_EVENT_IO_CLOSED` until it is closed.

### Programs without windows

Servers and command line tools link `NativeKit::nativekit_io` instead of
`NativeKit::nativekit` (`find_package(NativeKit COMPONENTS io)`). It has the
event queue, clock, tasks, executors, file resources, the HTTP client and
server, and `nativekit_io.h`, with the same names and ABI, and loads no GTK,
X11, Wayland or Cocoa. A process uses one of the two libraries, never both. See
`decisions/0024-headless-async-io-subsystem.md`.

## URI resources and sharing

`nk_resource` carries an absolute URI plus optional MIME type and display name.
It deliberately does not expose a filesystem path. Resource-bearing dialog and
clipboard events use `nk_resource_list`; decode individual items with
`nk_resource_event_item()` while the event remains alive.

`nk_shell_open_resource()` views one URI. `nk_share()` hands optional text and
resource URIs to the platform share UI or platform-equivalent resource handoff;
success means the handoff was accepted, not that a recipient consumed the
content. macOS uses its native share picker, while Linux and Win32 preserve the
same URI list through the system clipboard because those desktop application
models do not provide a common unpackaged share-sheet data contract. The browser
uses Web Share when permission and a user gesture allow it. Resource clipboard
reads remain asynchronous and complete with `NK_EVENT_CLIPBOARD_RESOURCES_COMPLETE`.

Android forwards `content:` grants through intents and never exports `file:` URIs.
Callers must keep the URI and respect its reported readable, writable, and
persisted flags rather than attempting to derive a local path.
Resource-producing Android APIs ask `ContentResolver` for the effective MIME
type and `OpenableColumns.DISPLAY_NAME`. Providers may omit either value; the
final URI path segment is used as a display-name fallback.

The core `nk_resource_cache` deduplicates complete readable loads by exact URI.
`nk_resource_cache_load()` reads synchronously; `nk_resource_cache_load_async()`
joins an existing load when possible and returns a request ID for the shared
operation. A cache entry remains available until explicitly removed or cleared,
and asynchronously failed entries remain cached so retry requires an intentional
remove.

Each load returns an independently owned `nk_resource_asset` view. Removing or
clearing the cache does not invalidate existing views, which retain their
completed bytes. Asset state, result, size, URI, and byte-copy operations are
safe from worker threads; cache mutation and asset destruction remain
UI-thread-only. Async completion uses `NK_EVENT_RESOURCE_CACHE_READY` or
`NK_EVENT_RESOURCE_CACHE_LOAD_FAILED`, with the asset handle in `source` and
the underlying request ID in `request_id`.

Persistable Android grants are process-independent resources with a finite
system quota. `nk_resource_get_persisted_access()` reports the access currently
retained for a `content:` URI. `nk_resource_set_persisted_access()` idempotently
sets the desired readable/writable mask; passing zero releases all retained
access. Its output is the actual mask and includes `NK_RESOURCE_PERSISTED` when
any access remains. Acquiring access succeeds only while Android has supplied a
persistable transient grant, such as a Storage Access Framework result. Other
platforms report this operation as unsupported.

Android host drops use the same resource-list decoder as dialogs, clipboard,
and incoming intents. `nk_resource_drop` supplies logical host coordinates;
`nk_resource_drop_event_text()` returns optional UTF-8 text, and
`nk_resource_event_item()` decodes each dropped URI. Mixed text/resource drops
are represented by one event.

URI contents are accessed through opaque resource-stream handles.
`nk_resource_open()` runs on the UI thread and accepts explicit read, write,
create, and truncate flags. Reads, writes, seeks, information queries, and close
may run on worker threads. Reads and writes may transfer fewer bytes than
requested; callers repeat them until complete. A stream advertises whether it is
seekable and whether its size is known. Unknown sizes are reported as
`UINT64_MAX`.

Android opens both `content:` and local `file:` resources through
`ContentResolver`, retaining the detached descriptor until the stream closes.
When the provider exposes a regular descriptor, `nk_resource_stream_info_get()`
also reports its current byte size with `NK_RESOURCE_STREAM_SIZE_KNOWN`.
Desktop backends open RFC 8089 local `file:` URIs directly and reject other
schemes. `NK_CAP_RESOURCE_IO` reports this support independently from system
sharing support.

On Web, `nk_resource_open()` currently supports write-only streams for retained
File System Access save handles. The stream is seekable and memory-backed, so
callers can use the same write/seek contract as other backends; closing it
queues a browser `createWritable()`/`write()`/`close()` flush for the next event
pump. Web reads remain asynchronous through `nk_resource_load_async()`, and
browser permission handles are runtime-scoped, so the persisted-access APIs
remain unsupported.

## Notifications

Notification submission is asynchronous. `nk_notification_show()` copies its
inputs and returns a request ID; `DELIVERED` or `FAILED` reports whether the
desktop accepted it. Activation and dismissal may arrive later. Explicitly
closing a live request removes the native notification and emits `DISMISSED`.

Notification availability is still subject to runtime policy. The Linux desktop
must provide `org.freedesktop.Notifications`, macOS may request user permission,
and Windows must expose a notification area. These failures remain observable
instead of being treated as successful delivery.

Android creates a default notification channel and requests notification
permission through an internal proxy activity when required. Taps and user
dismissals are routed through an internal receiver while the NativeKit runtime
is alive; permission denial produces `NK_EVENT_NOTIFICATION_FAILED`.

iOS submits notifications through `UNUserNotificationCenter`. The first request
may prompt for permission; denial produces `NK_EVENT_NOTIFICATION_FAILED`.
Delivery, activation, dismissal, and explicit close use the same request IDs as
the other backends. Silent notifications suppress sound, while icon paths are
copied as notification attachments when iOS accepts the file.

Web notifications use the browser Notifications API. The first request may
prompt for permission, browser policy can require a user activation, and the
browser's default display lifetime controls timeout because the API has no
portable programmatic timeout. Permission denial and unavailable notification
support produce `NK_EVENT_NOTIFICATION_FAILED`.
