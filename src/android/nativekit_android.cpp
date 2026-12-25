#include "nativekit_mobile.h"
#include "nativekit_accessibility.h"
#include "nativekit_clipboard.h"
#include "nativekit_dialog.h"
#include "nativekit_graphics.h"
#include "nativekit_gamepad.h"
#include "nativekit_haptics.h"
#include "nativekit_input.h"
#include "nativekit_joystick.h"
#include "nativekit_notification.h"
#include "nativekit_resource.h"
#include "nativekit_system.h"
#include "nativekit_webview.h"
#include "nativekit_window.h"

#include "core/accessibility_tree.hpp"
#include "core/boundary.hpp"
#include "core/error.hpp"
#include "core/executor.hpp"
#include "core/frame_request.hpp"
#include "core/frame_backend.hpp"
#include "core/graphics_frame_target.hpp"
#include "core/graphics_image_registry.h"
#include "core/gamepad_events.hpp"
#include "core/haptics_internal.hpp"
#include "core/runtime.hpp"
#include "core/sensor_internal.hpp"
#include "core/system_internal.hpp"
#include "core/text_edit_transaction.hpp"
#include "core/text_input_geometry.hpp"
#include "android/nativekit_android_internal.hpp"

#include <jni.h>
#include <android/native_window_jni.h>
#include <EGL/egl.h>
#include <dlfcn.h>

#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>

#include <climits>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

JavaVM *java_vm = nullptr;

struct AndroidHost final : nk::core::Resource {
    nk_handle handle = NK_INVALID_HANDLE;
    jobject view_group = nullptr;
    nk_mobile_lifecycle_state lifecycle = NK_MOBILE_LIFECYCLE_ACTIVE;
};

struct AndroidWebView final : nk::core::Resource {
    nk_handle handle = NK_INVALID_HANDLE;
    nk_handle host = NK_INVALID_HANDLE;
    jobject view = nullptr;
    bool navigation_policy = false;
};

struct AndroidSemanticNode {
    nk_accessibility_node_id id = NK_ACCESSIBILITY_ROOT;
    nk_accessibility_node_id parent = NK_ACCESSIBILITY_ROOT;
    uint32_t child_index = 0;
};
using AndroidSemanticTree = nk::core::AccessibilityTree<AndroidSemanticNode>;

struct AndroidSurface final : nk::core::Resource {
    nk_handle handle = NK_INVALID_HANDLE;
    nk_handle host = NK_INVALID_HANDLE;
    jobject view = nullptr;
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLConfig config = nullptr;
    EGLContext context = EGL_NO_CONTEXT;
    std::atomic<EGLSurface> surface{EGL_NO_SURFACE};
    ANativeWindow *window = nullptr;
    nk_graphics_api api = NK_GRAPHICS_OPENGL_ES;
    uint32_t major_version = 2;
    uint32_t minor_version = 0;
    uint32_t context_flags = 0;
    std::shared_ptr<AndroidSurface> shared_surface;
    uint32_t share_dependents = 0;
    bool destroying = false;
    nk_surface_frame_callback frame_callback = nullptr;
    void *frame_user_data = nullptr;
    nk::core::FrameRequestState frame_requests;
    std::array<nk_input_action, NK_KEY_LAST + 1> keys{};
    std::array<nk_input_action, NK_POINTER_BUTTON_LAST + 1> pointer_buttons{};
    double pointer_x = 0;
    double pointer_y = 0;
    int32_t width = 0;
    int32_t height = 0;
    int32_t framebuffer_width = 0;
    int32_t framebuffer_height = 0;
    std::atomic<int32_t> pending_framebuffer_width{0};
    std::atomic<int32_t> pending_framebuffer_height{0};
    /* PLATFORM/JNI and RENDER both observe this lifecycle bit. */
    std::atomic<bool> frame_prepared{false};
    std::atomic<bool> resize_pending{false};
    std::atomic<bool> surface_destroy_pending{false};
    std::atomic<bool> context_lost{false};
    std::atomic<uint32_t> context_generation{1};
    bool releasing_surface_window = false;
    jobject pending_surface = nullptr;
    /* The tree's shape, which updates are checked against; the nodes themselves live in Java. */
    nk::core::AccessibilityTree<AndroidSemanticNode> semantic_tree;
    nk_text_input_state text_input_state{};
    bool text_input_state_set = false;
    std::vector<nk_text_input_rect> text_input_selection_rects;
    std::vector<nk_text_input_rect> text_input_composition_rects;
    std::vector<nk_text_input_range_rect> text_input_selection_range_rects;
    std::vector<nk_text_input_range_rect> text_input_composition_range_rects;
};

struct AndroidJoystick final : nk::core::Resource {
    nk_handle handle = NK_INVALID_HANDLE;
    int32_t device_id = 0;
    std::string name;
    std::string guid;
    std::array<float, NK_GAMEPAD_AXIS_COUNT> axes{};
    std::array<uint8_t, NK_GAMEPAD_BUTTON_COUNT> buttons{};
};

struct NavigationDecision {
    nk_handle webview;
    std::string url;
};

std::unordered_map<nk_handle, std::shared_ptr<AndroidHost>> hosts;
std::unordered_map<nk_handle, std::shared_ptr<AndroidWebView>> webviews;
std::unordered_map<nk_handle, std::shared_ptr<AndroidSurface>> surfaces;
std::unordered_map<nk_handle, nk_orientation> display_orientations;
nk_orientation last_device_orientation = NK_ORIENTATION_UNKNOWN;
nk_handle keep_awake_host = NK_INVALID_HANDLE;
std::unordered_map<int32_t, std::shared_ptr<AndroidJoystick>> joysticks;
EGLDisplay egl_display = EGL_NO_DISPLAY;

struct AndroidFrameProbe {
    nk_surface_frame frame = NK_INVALID_HANDLE;
    nk_surface_frame_target target{};
    uint32_t delay_ms = 0;
    nk_result render_result = NK_ERROR_UNKNOWN;
    bool render_executor = false;
};

std::atomic<int32_t> last_android_render_probe_status{-1};
std::atomic<uint64_t> last_android_render_surface_api_violations{0};

void discard_android_frame_probe(void *data) noexcept {
    delete static_cast<AndroidFrameProbe *>(data);
}

struct AndroidFrameCompletion {
    nk_surface_frame frame = NK_INVALID_HANDLE;
    nk_result render_result = NK_ERROR_UNKNOWN;
};

void destroy_android_frame_completion(void *data) noexcept {
    auto *completion = static_cast<AndroidFrameCompletion *>(data);
    if (completion && completion->frame != NK_INVALID_HANDLE) {
        (void)nk_surface_cancel_frame(completion->frame);
        completion->frame = NK_INVALID_HANDLE;
    }
    delete completion;
}

void NK_CALL finish_android_frame_completion(void *data) {
    auto *completion = static_cast<AndroidFrameCompletion *>(data);
    if (!completion || completion->frame == NK_INVALID_HANDLE)
        return;
    if (completion->render_result == NK_OK)
        (void)nk_surface_present_frame(completion->frame);
    else
        (void)nk_surface_cancel_frame(completion->frame);
    completion->frame = NK_INVALID_HANDLE;
}

void destroy_unsubmitted_android_completion(AndroidFrameCompletion *completion) noexcept {
    if (!completion)
        return;
    /* This only runs when dispatching the platform completion failed. The
       runtime shutdown path owns the still-open frame ticket in that case. */
    completion->frame = NK_INVALID_HANDLE;
    delete completion;
}

void NK_CALL run_android_frame_probe(void *data) {
    auto *probe = static_cast<AndroidFrameProbe *>(data);
    if (!probe)
        return;
    if (probe->delay_ms)
        std::this_thread::sleep_for(std::chrono::milliseconds(probe->delay_ms));
    probe->render_executor = nk::core::executor_current() == NK_EXECUTOR_RENDER;
    nk::core::reset_render_surface_api_violations();
    nk::core::set_render_surface_api_guard(true);
    const nk_result bound = nk_graphics_bind_frame_target(&probe->target);
    if (bound == NK_OK) {
        probe->render_result = nk_frame_backend_submit(&probe->target);
        if (probe->render_result == NK_OK)
            nk::core::mark_frame_render_submitted(probe->frame);
        (void)nk_graphics_unbind_frame_target(&probe->target);
    } else {
        probe->render_result = bound;
    }
    nk::core::set_render_surface_api_guard(false);
    last_android_render_probe_status.store(probe->render_executor ? 0 : 1,
                                           std::memory_order_release);
    last_android_render_surface_api_violations.store(nk::core::render_surface_api_violations(),
                                                     std::memory_order_release);
    auto *completion =
        new (std::nothrow) AndroidFrameCompletion{probe->frame, probe->render_result};
    probe->frame = NK_INVALID_HANDLE;
    if (!completion) {
        /* The render task cleanup owns probe after it was queued. */
        return;
    }
    if (nk::core::dispatch_to_executor(NK_EXECUTOR_PLATFORM, &finish_android_frame_completion,
                                       completion, &destroy_android_frame_completion,
                                       sizeof(AndroidFrameCompletion)) != NK_OK) {
        /* Runtime shutdown drains the ticket registry after RENDER joins. */
        destroy_unsubmitted_android_completion(completion);
    }
}

std::unordered_map<nk_request_id, nk_handle> evaluations;
std::unordered_map<nk_request_id, NavigationDecision> navigation_decisions;
struct DialogRequest {
    uint32_t operation;
};

enum class AndroidPickerMode : jint { open = 1, save = 2, directory = 3 };
enum class AndroidDialogCommand : jint { open = 101, save = 102, directory = 103 };

struct ResourceValue {
    uint32_t flags = 0;
    std::string uri;
    std::string mime_type;
    std::string display_name;
};

struct AndroidResourceStream final : nk::core::Resource {
    ~AndroidResourceStream() override {
        if (fd >= 0)
            ::close(fd);
    }

    std::mutex mutex;
    int fd = -1;
    uint32_t flags = 0;
};

std::unordered_map<nk_request_id, DialogRequest> file_dialogs;
std::unordered_map<nk_request_id, bool> notifications;

std::vector<std::byte> bytes(const char *value) {
    if (!value)
        return {};
    const auto *first = reinterpret_cast<const std::byte *>(value);
    return {first, first + std::char_traits<char>::length(value)};
}

template <typename T> std::vector<std::byte> bytes_of(const T &value) {
    const auto *first = reinterpret_cast<const std::byte *>(&value);
    return {first, first + sizeof(value)};
}

std::string controller_guid(const std::string &descriptor) {
    auto hash = [&](uint64_t seed) {
        uint64_t value = seed;
        for (const unsigned char byte : descriptor) {
            value ^= byte;
            value *= UINT64_C(1099511628211);
        }
        return value;
    };
    const uint64_t first = hash(UINT64_C(1469598103934665603));
    const uint64_t second = hash(UINT64_C(1099511628211));
    char guid[33]{};
    std::snprintf(guid, sizeof(guid), "%016llx%016llx", static_cast<unsigned long long>(first),
                  static_cast<unsigned long long>(second));
    return guid;
}

std::string to_utf8(JNIEnv *env, jstring value) {
    if (!value)
        return {};
    const auto length = env->GetStringLength(value);
    const auto *characters = env->GetStringChars(value, nullptr);
    if (!characters)
        return {};
    std::string result;
    result.reserve(static_cast<std::size_t>(length));
    for (jsize index = 0; index < length; ++index) {
        std::uint32_t codepoint = characters[index];
        if (codepoint >= 0xd800 && codepoint <= 0xdbff && index + 1 < length) {
            const std::uint32_t low = characters[index + 1];
            if (low >= 0xdc00 && low <= 0xdfff) {
                codepoint = UINT32_C(0x10000) + ((codepoint - 0xd800) << 10) + (low - 0xdc00);
                ++index;
            }
        }
        if (codepoint <= 0x7f) {
            result.push_back(static_cast<char>(codepoint));
        } else if (codepoint <= 0x7ff) {
            result.push_back(static_cast<char>(0xc0 | (codepoint >> 6)));
            result.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
        } else if (codepoint <= 0xffff) {
            result.push_back(static_cast<char>(0xe0 | (codepoint >> 12)));
            result.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3f)));
            result.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
        } else {
            result.push_back(static_cast<char>(0xf0 | (codepoint >> 18)));
            result.push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3f)));
            result.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3f)));
            result.push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
        }
    }
    env->ReleaseStringChars(value, characters);
    return result;
}

jstring from_utf8(JNIEnv *env, const char *value) {
    if (!value)
        return nullptr;
    const auto length = std::char_traits<char>::length(value);
    auto array = env->NewByteArray(static_cast<jsize>(length));
    if (!array)
        return nullptr;
    env->SetByteArrayRegion(array, 0, static_cast<jsize>(length),
                            reinterpret_cast<const jbyte *>(value));
    auto string_class = env->FindClass("java/lang/String");
    auto constructor = string_class
                           ? env->GetMethodID(string_class, "<init>", "([BLjava/lang/String;)V")
                           : nullptr;
    auto encoding = env->NewStringUTF("UTF-8");
    auto result =
        constructor
            ? static_cast<jstring>(env->NewObject(string_class, constructor, array, encoding))
            : nullptr;
    if (encoding)
        env->DeleteLocalRef(encoding);
    if (string_class)
        env->DeleteLocalRef(string_class);
    env->DeleteLocalRef(array);
    return result;
}

jobjectArray resource_strings(JNIEnv *env, const nk_resource *resources, uint32_t count,
                              const char *nk_resource::*member) {
    auto string_class = env->FindClass("java/lang/String");
    if (!string_class)
        return nullptr;
    auto result = env->NewObjectArray(static_cast<jsize>(count), string_class, nullptr);
    env->DeleteLocalRef(string_class);
    for (uint32_t index = 0; result && index < count; ++index) {
        auto value = from_utf8(env, resources[index].*member);
        if (value) {
            env->SetObjectArrayElement(result, static_cast<jsize>(index), value);
            env->DeleteLocalRef(value);
        }
    }
    return result;
}

nk_result validate_resources(const nk_resource *resources, uint32_t count, bool allow_empty) {
    if (count > static_cast<uint32_t>(INT_MAX) || (!count && !allow_empty) ||
        (count && !resources)) {
        nk::core::set_error("resource list is missing or empty");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    for (uint32_t index = 0; index < count; ++index) {
        if (resources[index].struct_size < sizeof(nk_resource) || !resources[index].uri ||
            !*resources[index].uri || !std::strchr(resources[index].uri, ':')) {
            nk::core::set_error("resource descriptor or URI is invalid");
            return NK_ERROR_INVALID_ARGUMENT;
        }
    }
    return NK_OK;
}

JNIEnv *environment() {
    if (!java_vm)
        return nullptr;
    JNIEnv *env = nullptr;
    if (java_vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK)
        return nullptr;
    return env;
}

JNIEnv *attach_environment(bool *attached) {
    if (attached)
        *attached = false;
    if (!java_vm)
        return nullptr;
    JNIEnv *env = nullptr;
    const auto state = java_vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6);
    if (state == JNI_OK)
        return env;
    if (state != JNI_EDETACHED || java_vm->AttachCurrentThread(&env, nullptr) != JNI_OK)
        return nullptr;
    if (attached)
        *attached = true;
    return env;
}

void detach_environment(bool attached) {
    if (attached && java_vm)
        java_vm->DetachCurrentThread();
}

bool clear_java_exception(JNIEnv *env, const char *operation) {
    if (!env->ExceptionCheck())
        return false;
    env->ExceptionClear();
    nk::core::set_error(operation);
    return true;
}

jclass bridge_class(JNIEnv *env) {
    auto *bridge = env->FindClass("io/nativekit/NativeKitBridge");
    if (clear_java_exception(env, "Android NativeKitBridge class is unavailable"))
        return nullptr;
    return bridge;
}

std::shared_ptr<AndroidHost> host(nk_handle handle) {
    return std::dynamic_pointer_cast<AndroidHost>(
        nk::core::handles().get(handle, nk::core::ResourceType::mobile_host));
}

std::shared_ptr<AndroidWebView> webview(nk_handle handle) {
    return std::dynamic_pointer_cast<AndroidWebView>(
        nk::core::handles().get(handle, nk::core::ResourceType::webview));
}

std::shared_ptr<AndroidSurface> surface(nk_handle handle) {
    return std::dynamic_pointer_cast<AndroidSurface>(
        nk::core::handles().get(handle, nk::core::ResourceType::surface));
}

std::shared_ptr<AndroidJoystick> joystick(nk_handle handle) {
    return std::dynamic_pointer_cast<AndroidJoystick>(
        nk::core::handles().get(handle, nk::core::ResourceType::joystick));
}

std::shared_ptr<AndroidJoystick> joystick_device(int32_t device) {
    const auto found = joysticks.find(device);
    return found == joysticks.end() ? nullptr : found->second;
}

std::shared_ptr<AndroidResourceStream> resource_stream(nk_handle handle) {
    return std::dynamic_pointer_cast<AndroidResourceStream>(
        nk::core::handles().get(handle, nk::core::ResourceType::resource_stream));
}

std::shared_ptr<AndroidHost> context_host() {
    return hosts.empty() ? nullptr : hosts.begin()->second;
}

std::shared_ptr<AndroidHost> active_context_host() {
    for (const auto &[handle, resource] : hosts) {
        (void)handle;
        if (resource->lifecycle != NK_MOBILE_LIFECYCLE_BACKGROUND)
            return resource;
    }
    return nullptr;
}

nk_result require_thread() {
    return nk::core::require_ui_thread();
}

nk_result java_void_webview(const std::shared_ptr<AndroidWebView> &resource, const char *name,
                            const char *signature, jvalue *arguments) {
    auto *env = environment();
    if (!env) {
        nk::core::set_error("Android JNI environment is unavailable on the UI thread");
        return NK_ERROR_WRONG_THREAD;
    }
    auto *bridge = bridge_class(env);
    if (!bridge)
        return NK_ERROR_UNKNOWN;
    auto method = env->GetStaticMethodID(bridge, name, signature);
    if (!method || clear_java_exception(env, "Android NativeKitBridge method is unavailable")) {
        env->DeleteLocalRef(bridge);
        return NK_ERROR_UNKNOWN;
    }
    env->CallStaticVoidMethodA(bridge, method, arguments);
    env->DeleteLocalRef(bridge);
    if (clear_java_exception(env, "Android WebView operation failed"))
        return NK_ERROR_UNKNOWN;
    (void)resource;
    return NK_OK;
}

nk_result java_void_surface(const std::shared_ptr<AndroidSurface> &resource, const char *name,
                            const char *signature, jvalue *arguments) {
    auto *env = environment();
    if (!env) {
        nk::core::set_error("Android JNI environment is unavailable on the UI thread");
        return NK_ERROR_WRONG_THREAD;
    }
    auto *bridge = bridge_class(env);
    if (!bridge)
        return NK_ERROR_UNKNOWN;
    auto method = env->GetStaticMethodID(bridge, name, signature);
    if (method)
        env->CallStaticVoidMethodA(bridge, method, arguments);
    env->DeleteLocalRef(bridge);
    if (!method || clear_java_exception(env, "Android graphics surface operation failed"))
        return NK_ERROR_UNKNOWN;
    (void)resource;
    return NK_OK;
}

bool java_boolean(const char *name, const char *signature, jvalue *arguments, bool *out_value) {
    auto *env = environment();
    if (!env || !out_value)
        return false;
    auto *bridge = bridge_class(env);
    if (!bridge)
        return false;
    const auto method = env->GetStaticMethodID(bridge, name, signature);
    if (!method) {
        env->DeleteLocalRef(bridge);
        clear_java_exception(env, "Android NativeKitBridge method is unavailable");
        return false;
    }
    *out_value = env->CallStaticBooleanMethodA(bridge, method, arguments) == JNI_TRUE;
    env->DeleteLocalRef(bridge);
    return !clear_java_exception(env, "Android NativeKitBridge operation failed");
}

int android_sensor_type(nk_sensor_type type) {
    switch (type) {
    case NK_SENSOR_ACCELEROMETER:
        return 1; // Sensor.TYPE_ACCELEROMETER
    case NK_SENSOR_GYROSCOPE:
        return 4; // Sensor.TYPE_GYROSCOPE
    case NK_SENSOR_MAGNETOMETER:
        return 2; // Sensor.TYPE_MAGNETIC_FIELD
    case NK_SENSOR_GRAVITY:
        return 9; // Sensor.TYPE_GRAVITY
    case NK_SENSOR_LINEAR_ACCELERATION:
        return 10; // Sensor.TYPE_LINEAR_ACCELERATION
    case NK_SENSOR_ROTATION_VECTOR:
        return 11; // Sensor.TYPE_ROTATION_VECTOR
    default:
        return 0;
    }
}

void emit_text(nk_event_kind kind, nk_handle source, const char *text, nk_result result = NK_OK,
               nk_request_id request = NK_INVALID_REQUEST_ID, uint32_t flags = 0) {
    nk::core::QueuedEvent event;
    event.kind = kind;
    event.source = source;
    event.result = result;
    event.request_id = request;
    event.flags = flags;
    event.data = bytes(text);
    nk::core::push_event(std::move(event));
}

void cancel_webview_requests(nk_handle source) {
    for (auto item = evaluations.begin(); item != evaluations.end();) {
        if (item->second != source) {
            ++item;
            continue;
        }
        emit_text(NK_EVENT_WEBVIEW_EVAL_COMPLETE, source, nullptr, NK_ERROR_INVALID_REQUEST,
                  item->first);
        item = evaluations.erase(item);
    }
    for (auto item = navigation_decisions.begin(); item != navigation_decisions.end();) {
        if (item->second.webview == source)
            item = navigation_decisions.erase(item);
        else
            ++item;
    }
}

std::vector<std::byte> resource_payload(bool accepted,
                                        const std::vector<ResourceValue> &resources) {
    const auto items_offset = sizeof(nk_resource_list);
    const auto strings_offset = items_offset + resources.size() * sizeof(nk_resource_item);
    std::size_t size = strings_offset;
    for (const auto &resource : resources) {
        size += resource.uri.size() + 1;
        if (!resource.mime_type.empty())
            size += resource.mime_type.size() + 1;
        if (!resource.display_name.empty())
            size += resource.display_name.size() + 1;
    }
    std::vector<std::byte> result(size);
    const nk_resource_list header{accepted ? 1u : 0u, static_cast<uint32_t>(resources.size()),
                                  static_cast<uint32_t>(items_offset),
                                  static_cast<uint32_t>(strings_offset)};
    std::memcpy(result.data(), &header, sizeof(header));
    std::size_t cursor = strings_offset;
    for (std::size_t index = 0; index < resources.size(); ++index) {
        const auto &resource = resources[index];
        nk_resource_item item{};
        item.flags = resource.flags;
        auto append = [&](const std::string &value, uint32_t &offset) {
            if (value.empty())
                return;
            offset = static_cast<uint32_t>(cursor);
            std::memcpy(result.data() + cursor, value.c_str(), value.size() + 1);
            cursor += value.size() + 1;
        };
        append(resource.uri, item.uri_offset);
        append(resource.mime_type, item.mime_type_offset);
        append(resource.display_name, item.display_name_offset);
        std::memcpy(result.data() + items_offset + index * sizeof(item), &item, sizeof(item));
    }
    return result;
}

std::vector<std::byte> received_share_payload(const std::string &text, const std::string &subject,
                                              const std::vector<ResourceValue> &resources) {
    auto packed_resources = resource_payload(false, resources);
    const auto prefix = sizeof(nk_received_share);
    nk_resource_list list{};
    std::memcpy(&list, packed_resources.data(), sizeof(list));
    list.items_offset += prefix;
    list.strings_offset += prefix;
    std::memcpy(packed_resources.data(), &list, sizeof(list));
    for (uint32_t index = 0; index < list.item_count; ++index) {
        nk_resource_item item{};
        const auto offset = sizeof(nk_resource_list) + index * sizeof(item);
        std::memcpy(&item, packed_resources.data() + offset, sizeof(item));
        item.uri_offset += prefix;
        if (item.mime_type_offset)
            item.mime_type_offset += prefix;
        if (item.display_name_offset)
            item.display_name_offset += prefix;
        std::memcpy(packed_resources.data() + offset, &item, sizeof(item));
    }
    std::vector<std::byte> result(prefix + packed_resources.size() +
                                  (text.empty() ? 0 : text.size() + 1) +
                                  (subject.empty() ? 0 : subject.size() + 1));
    nk_received_share share{};
    share.resources_offset = prefix;
    std::memcpy(result.data() + prefix, packed_resources.data(), packed_resources.size());
    auto cursor = prefix + packed_resources.size();
    if (!text.empty()) {
        share.text_offset = static_cast<uint32_t>(cursor);
        std::memcpy(result.data() + cursor, text.c_str(), text.size() + 1);
        cursor += text.size() + 1;
    }
    if (!subject.empty()) {
        share.subject_offset = static_cast<uint32_t>(cursor);
        std::memcpy(result.data() + cursor, subject.c_str(), subject.size() + 1);
    }
    std::memcpy(result.data(), &share, sizeof(share));
    return result;
}

std::vector<std::byte> resource_drop_payload(float x, float y, const std::string &text,
                                             const std::vector<ResourceValue> &resources) {
    auto packed_resources = resource_payload(false, resources);
    const auto prefix = sizeof(nk_resource_drop);
    nk_resource_list list{};
    std::memcpy(&list, packed_resources.data(), sizeof(list));
    list.items_offset += prefix;
    list.strings_offset += prefix;
    std::memcpy(packed_resources.data(), &list, sizeof(list));
    for (uint32_t index = 0; index < list.item_count; ++index) {
        nk_resource_item item{};
        const auto offset = sizeof(nk_resource_list) + index * sizeof(item);
        std::memcpy(&item, packed_resources.data() + offset, sizeof(item));
        item.uri_offset += prefix;
        if (item.mime_type_offset)
            item.mime_type_offset += prefix;
        if (item.display_name_offset)
            item.display_name_offset += prefix;
        std::memcpy(packed_resources.data() + offset, &item, sizeof(item));
    }
    std::vector<std::byte> result(prefix + packed_resources.size() +
                                  (text.empty() ? 0 : text.size() + 1));
    nk_resource_drop drop{};
    drop.resources_offset = prefix;
    drop.x = x;
    drop.y = y;
    std::memcpy(result.data() + prefix, packed_resources.data(), packed_resources.size());
    if (!text.empty()) {
        drop.text_offset = static_cast<uint32_t>(prefix + packed_resources.size());
        std::memcpy(result.data() + drop.text_offset, text.c_str(), text.size() + 1);
    }
    std::memcpy(result.data(), &drop, sizeof(drop));
    return result;
}

nk_result start_file_dialog(uint32_t operation, nk_handle parent,
                            const nk_file_dialog_options *options, nk_request_id *out_request) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    if (!options || options->struct_size < sizeof(nk_file_dialog_options) || !out_request ||
        (options->filter_count && !options->filters)) {
        nk::core::set_error("file dialog options or output is missing or invalid");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    AndroidPickerMode mode;
    switch (operation) {
    case NK_DIALOG_OPEN_RESOURCE:
        mode = AndroidPickerMode::open;
        break;
    case NK_DIALOG_SAVE_RESOURCE:
        mode = AndroidPickerMode::save;
        break;
    case NK_DIALOG_SELECT_RESOURCE_DIRECTORY:
        mode = AndroidPickerMode::directory;
        break;
    default:
        nk::core::set_error("invalid Android dialog operation");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    auto host_resource = parent ? host(parent) : context_host();
    if (!host_resource) {
        nk::core::set_error("Android file dialogs require an attached mobile host");
        return parent ? NK_ERROR_INVALID_HANDLE : NK_ERROR_UNSUPPORTED;
    }
    auto *env = environment();
    auto *bridge = env ? bridge_class(env) : nullptr;
    if (!env || !bridge)
        return NK_ERROR_UNKNOWN;
    auto method = env->GetStaticMethodID(
        bridge, "startFileDialog",
        "(Landroid/view/ViewGroup;JIILjava/lang/String;Ljava/lang/String;[Ljava/lang/String;)Z");
    auto title = from_utf8(env, options->title);
    auto suggested_name = from_utf8(env, options->suggested_name);
    auto string_class = env->FindClass("java/lang/String");
    auto patterns = string_class ? env->NewObjectArray(static_cast<jsize>(options->filter_count),
                                                       string_class, nullptr)
                                 : nullptr;
    for (uint32_t index = 0; patterns && index < options->filter_count; ++index) {
        auto pattern = from_utf8(env, options->filters[index].patterns);
        env->SetObjectArrayElement(patterns, static_cast<jsize>(index), pattern);
        if (pattern)
            env->DeleteLocalRef(pattern);
    }
    const auto request = nk::core::next_request_id();
    const auto started =
        method && env->CallStaticBooleanMethod(bridge, method, host_resource->view_group,
                                               static_cast<jlong>(request), static_cast<jint>(mode),
                                               static_cast<jint>(options->flags), title,
                                               suggested_name, patterns);
    if (patterns)
        env->DeleteLocalRef(patterns);
    if (string_class)
        env->DeleteLocalRef(string_class);
    if (suggested_name)
        env->DeleteLocalRef(suggested_name);
    if (title)
        env->DeleteLocalRef(title);
    env->DeleteLocalRef(bridge);
    if (!method || clear_java_exception(env, "Android file dialog launch failed") || !started) {
        nk::core::set_error("Android could not launch the system document picker");
        return NK_ERROR_UNKNOWN;
    }
    file_dialogs.emplace(request, DialogRequest{operation});
    *out_request = request;
    return NK_OK;
}

nk_result copy_string_result(const std::string &value, char *buffer, uint32_t *inout_size) {
    if (!inout_size) {
        nk::core::set_error("string buffer size is null");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    if (value.size() >= std::numeric_limits<uint32_t>::max())
        return NK_ERROR_OUT_OF_MEMORY;
    const auto required = static_cast<uint32_t>(value.size() + 1);
    const auto capacity = *inout_size;
    *inout_size = required;
    if (!buffer || capacity < required) {
        nk::core::set_error("string buffer is too small");
        return NK_ERROR_BUFFER_TOO_SMALL;
    }
    std::memcpy(buffer, value.c_str(), required);
    return NK_OK;
}

nk_result destroy_webview(nk_handle handle) {
    const auto found = webviews.find(handle);
    if (found == webviews.end()) {
        nk::core::set_error("invalid Android WebView handle");
        return NK_ERROR_INVALID_HANDLE;
    }
    auto *env = environment();
    if (env && found->second->view) {
        jvalue arguments[1]{};
        arguments[0].l = found->second->view;
        java_void_webview(found->second, "destroy", "(Landroid/webkit/WebView;)V", arguments);
        env->DeleteGlobalRef(found->second->view);
        found->second->view = nullptr;
    }
    cancel_webview_requests(handle);
    webviews.erase(found);
    nk::core::handles().erase(handle, nk::core::ResourceType::webview);
    return NK_OK;
}

bool attach_surface_window(AndroidSurface &resource, JNIEnv *env, jobject java_surface) {
    if (!env || !java_surface)
        return false;
    resource.window = ANativeWindow_fromSurface(env, java_surface);
    if (!resource.window)
        return false;
    if (resource.api == NK_GRAPHICS_OPENGL_ES) {
        EGLint visual_id = 0;
        eglGetConfigAttrib(resource.display, resource.config, EGL_NATIVE_VISUAL_ID, &visual_id);
        ANativeWindow_setBuffersGeometry(resource.window, 0, 0, visual_id);
        EGLSurface egl_surface =
            eglCreateWindowSurface(resource.display, resource.config, resource.window, nullptr);
        if (egl_surface == EGL_NO_SURFACE) {
            ANativeWindow_release(resource.window);
            resource.window = nullptr;
            return false;
        }
        resource.surface.store(egl_surface, std::memory_order_release);
    }
    return true;
}

void apply_pending_resize(AndroidSurface &resource) {
    if (!resource.resize_pending.exchange(false, std::memory_order_acq_rel))
        return;
    resource.framebuffer_width = resource.pending_framebuffer_width.load(std::memory_order_relaxed);
    resource.framebuffer_height =
        resource.pending_framebuffer_height.load(std::memory_order_relaxed);
}

void emit_surface_ready(const AndroidSurface &resource) {
    nk::core::QueuedEvent ready;
    ready.kind = NK_EVENT_SURFACE_READY;
    ready.source = resource.handle;
    nk::core::push_event(std::move(ready));
}

void NK_CALL unbind_android_egl_on_render(void *data) {
    auto *display = static_cast<EGLDisplay *>(data);
    if (display && *display != EGL_NO_DISPLAY)
        eglMakeCurrent(*display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
}

/**
 * Waits until all work queued on NK_EXECUTOR_RENDER before this call has
 * finished and unbound EGL. Returns false only if called on the render thread
 * itself (deadlock safety), where the caller must defer destruction.
 */
bool wait_for_render_barrier(EGLDisplay display) noexcept {
    if (!nk::core::render_executor_physical())
        return true;
    if (nk::core::executor_current() == NK_EXECUTOR_RENDER) {
        if (display != EGL_NO_DISPLAY)
            eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        return false;
    }
    return nk::core::flush_render_executor(&unbind_android_egl_on_render, &display);
}

/** Tears down and recreates a lost EGLContext (and EGLSurface if attached) on PLATFORM. */
bool recreate_egl_context(AndroidSurface &resource) {
    if (resource.api != NK_GRAPHICS_OPENGL_ES || resource.destroying ||
        resource.display == EGL_NO_DISPLAY || !resource.config)
        return false;
    if (nk::core::render_executor_physical() &&
        nk::core::executor_current() != NK_EXECUTOR_RENDER) {
        (void)wait_for_render_barrier(resource.display);
    }
    const EGLSurface old_surface = resource.surface.load(std::memory_order_acquire);
    if (old_surface != EGL_NO_SURFACE)
        resource.surface.store(EGL_NO_SURFACE, std::memory_order_release);
    if (eglGetCurrentContext() == resource.context ||
        (old_surface != EGL_NO_SURFACE && eglGetCurrentSurface(EGL_DRAW) == old_surface)) {
        eglMakeCurrent(resource.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
    if (old_surface != EGL_NO_SURFACE) {
        eglDestroySurface(resource.display, old_surface);
    }
    if (resource.context != EGL_NO_CONTEXT) {
        eglDestroyContext(resource.display, resource.context);
        resource.context = EGL_NO_CONTEXT;
    }
    if (resource.shared_surface && !resource.shared_surface->destroying &&
        (resource.shared_surface->context_lost.load(std::memory_order_acquire) ||
         resource.shared_surface->context == EGL_NO_CONTEXT)) {
        (void)recreate_egl_context(*resource.shared_surface);
    }
    EGLint context_attributes[] = {EGL_CONTEXT_CLIENT_VERSION,
                                   static_cast<EGLint>(resource.major_version), EGL_NONE};
    eglBindAPI(EGL_OPENGL_ES_API);
    EGLContext share_ctx = EGL_NO_CONTEXT;
    if (resource.shared_surface && !resource.shared_surface->destroying &&
        !resource.shared_surface->context_lost.load(std::memory_order_acquire) &&
        resource.shared_surface->context != EGL_NO_CONTEXT) {
        share_ctx = resource.shared_surface->context;
    }
    EGLContext next_context =
        eglCreateContext(resource.display, resource.config, share_ctx, context_attributes);
    if (next_context == EGL_NO_CONTEXT && share_ctx != EGL_NO_CONTEXT) {
        /* A power-management EGL_CONTEXT_LOST invalidates the shared context too,
           even if the shared surface has not observed it yet. */
        if (resource.shared_surface && !resource.shared_surface->destroying &&
            recreate_egl_context(*resource.shared_surface)) {
            share_ctx = resource.shared_surface->context;
        } else {
            share_ctx = EGL_NO_CONTEXT;
        }
        eglBindAPI(EGL_OPENGL_ES_API);
        next_context =
            eglCreateContext(resource.display, resource.config, share_ctx, context_attributes);
        if (next_context == EGL_NO_CONTEXT && share_ctx != EGL_NO_CONTEXT) {
            share_ctx = EGL_NO_CONTEXT;
            next_context = eglCreateContext(resource.display, resource.config, EGL_NO_CONTEXT,
                                            context_attributes);
        }
    }
    if (next_context == EGL_NO_CONTEXT && eglInitialize(resource.display, nullptr, nullptr)) {
        eglBindAPI(EGL_OPENGL_ES_API);
        share_ctx = EGL_NO_CONTEXT;
        if (resource.shared_surface && !resource.shared_surface->destroying &&
            recreate_egl_context(*resource.shared_surface)) {
            share_ctx = resource.shared_surface->context;
        }
        next_context =
            eglCreateContext(resource.display, resource.config, share_ctx, context_attributes);
        if (next_context == EGL_NO_CONTEXT && share_ctx != EGL_NO_CONTEXT) {
            next_context = eglCreateContext(resource.display, resource.config, EGL_NO_CONTEXT,
                                            context_attributes);
        }
    }
    if (next_context == EGL_NO_CONTEXT) {
        resource.context_lost.store(true, std::memory_order_release);
        return false;
    }
    resource.context = next_context;
    const uint32_t next_gen =
        resource.context_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (next_gen == 0)
        resource.context_generation.store(1, std::memory_order_release);
    if (resource.window) {
        EGLint visual_id = 0;
        eglGetConfigAttrib(resource.display, resource.config, EGL_NATIVE_VISUAL_ID, &visual_id);
        ANativeWindow_setBuffersGeometry(resource.window, 0, 0, visual_id);
        EGLSurface egl_surface =
            eglCreateWindowSurface(resource.display, resource.config, resource.window, nullptr);
        if (egl_surface == EGL_NO_SURFACE) {
            resource.context_lost.store(true, std::memory_order_release);
            return false;
        }
        resource.surface.store(egl_surface, std::memory_order_release);
    }
    resource.context_lost.store(false, std::memory_order_release);
    return true;
}

void release_surface_window(AndroidSurface &resource) {
    if (resource.releasing_surface_window)
        return;
    resource.releasing_surface_window = true;
    struct ReleaseGuard {
        bool &flag;
        ~ReleaseGuard() { flag = false; }
    } guard{resource.releasing_surface_window};

    if (resource.frame_prepared.load(std::memory_order_acquire) ||
        nk::core::surface_has_open_frame(resource.handle)) {
        resource.surface_destroy_pending.store(true, std::memory_order_release);
        nk::core::mark_surface_frames_lost(resource.handle);
        if (!wait_for_render_barrier(resource.display))
            return;
        if (nk::core::executor_satisfies(NK_EXECUTOR_PLATFORM))
            nk::core::finish_surface_frame_completions(resource.handle);
        resource.frame_prepared.store(false, std::memory_order_release);
    } else if ((resource.surface.load(std::memory_order_acquire) != EGL_NO_SURFACE ||
                resource.window != nullptr) &&
               resource.display != EGL_NO_DISPLAY && nk::core::render_executor_physical() &&
               nk::core::executor_current() != NK_EXECUTOR_RENDER) {
        resource.surface_destroy_pending.store(true, std::memory_order_release);
        (void)wait_for_render_barrier(resource.display);
    }
    const bool was_ready = resource.window != nullptr;
    const EGLSurface old_surface = resource.surface.load(std::memory_order_acquire);
    if (old_surface != EGL_NO_SURFACE) {
        resource.surface.store(EGL_NO_SURFACE, std::memory_order_release);
        if (eglGetCurrentContext() == resource.context ||
            eglGetCurrentSurface(EGL_DRAW) == old_surface)
            eglMakeCurrent(resource.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroySurface(resource.display, old_surface);
    }
    if (resource.window) {
        ANativeWindow_release(resource.window);
        resource.window = nullptr;
    }
    resource.framebuffer_width = 0;
    resource.framebuffer_height = 0;
    resource.pending_framebuffer_width.store(0, std::memory_order_relaxed);
    resource.pending_framebuffer_height.store(0, std::memory_order_relaxed);
    resource.resize_pending.store(false, std::memory_order_release);
    resource.surface_destroy_pending.store(false, std::memory_order_release);
    if (was_ready && !resource.destroying) {
        nk::core::QueuedEvent lost;
        lost.kind = NK_EVENT_SURFACE_LOST;
        lost.source = resource.handle;
        nk::core::push_event(std::move(lost));
    }

    JNIEnv *env = environment();
    jobject pending = resource.pending_surface;
    resource.pending_surface = nullptr;
    if (resource.destroying) {
        if (env && pending)
            env->DeleteGlobalRef(pending);
        return;
    }
    if (pending) {
        if (attach_surface_window(resource, env, pending))
            emit_surface_ready(resource);
        else {
            nk::core::QueuedEvent lost;
            lost.kind = NK_EVENT_SURFACE_LOST;
            lost.source = resource.handle;
            nk::core::push_event(std::move(lost));
        }
        if (env)
            env->DeleteGlobalRef(pending);
    }
}

nk_result destroy_surface(nk_handle handle) {
    const auto found = surfaces.find(handle);
    if (found == surfaces.end()) {
        nk::core::set_error("invalid Android graphics surface handle");
        return NK_ERROR_INVALID_HANDLE;
    }
    auto resource = found->second;
    if (resource->share_dependents) {
        nk::core::set_error("graphics surface is still shared by another surface");
        return NK_ERROR_INVALID_REQUEST;
    }
    if (resource->frame_prepared.load(std::memory_order_acquire)) {
        nk::core::set_error("cannot destroy an Android graphics surface with a frame in flight");
        return NK_ERROR_INVALID_REQUEST;
    }
    auto device_surface = resource.get();
    while (device_surface->shared_surface)
        device_surface = device_surface->shared_surface.get();
    if (device_surface == resource.get())
        nk::core::settle_graphics_device_releases(nk_graphics_device{resource->handle});
    if (device_surface == resource.get() &&
        nk_core_graphics_device_has_references(nk_graphics_device{resource->handle})) {
        nk::core::set_error("graphics surface still owns retained sampled images");
        return NK_ERROR_INVALID_REQUEST;
    }
    resource->destroying = true;
    resource->frame_callback = nullptr;
    resource->frame_user_data = nullptr;
    if (auto *env = environment(); env && resource->view) {
        jvalue arguments[1]{};
        arguments[0].l = resource->view;
        java_void_surface(resource, "destroySurface", "(Landroid/view/SurfaceView;)V", arguments);
        env->DeleteGlobalRef(resource->view);
        resource->view = nullptr;
    }
    release_surface_window(*resource);
    if (resource->context != EGL_NO_CONTEXT) {
        eglDestroyContext(resource->display, resource->context);
        resource->context = EGL_NO_CONTEXT;
    }
    resource->display = EGL_NO_DISPLAY;
    if (resource->shared_surface)
        --resource->shared_surface->share_dependents;
    surfaces.erase(found);
    nk::core::handles().erase(handle, nk::core::ResourceType::surface);
    return NK_OK;
}

bool abandon_webview(nk_handle handle) {
    const auto found = webviews.find(handle);
    if (found == webviews.end())
        return false;
    if (auto *env = environment(); env && found->second->view)
        env->DeleteGlobalRef(found->second->view);
    found->second->view = nullptr;
    cancel_webview_requests(handle);
    webviews.erase(found);
    nk::core::handles().erase(handle, nk::core::ResourceType::webview);
    return true;
}

} // namespace

namespace nk::core::system_backend {

nk_result keep_awake_apply(bool enabled) noexcept {
    std::shared_ptr<AndroidHost> resource;
    if (enabled)
        resource = active_context_host();
    else if (const auto found = hosts.find(keep_awake_host); found != hosts.end())
        resource = found->second;
    else
        resource = context_host();
    auto *env = environment();
    auto *bridge = env ? bridge_class(env) : nullptr;
    if (!resource) {
        keep_awake_host = NK_INVALID_HANDLE;
        return enabled ? NK_ERROR_UNSUPPORTED : NK_OK;
    }
    if (!env || !bridge)
        return NK_ERROR_UNSUPPORTED;
    const auto method =
        env->GetStaticMethodID(bridge, "setKeepAwake", "(Landroid/view/ViewGroup;Z)Z");
    const auto applied =
        method && env->CallStaticBooleanMethod(bridge, method, resource->view_group,
                                               enabled ? JNI_TRUE : JNI_FALSE);
    env->DeleteLocalRef(bridge);
    if (!method || clear_java_exception(env, "Android keep-awake bridge is unavailable"))
        return NK_ERROR_UNKNOWN;
    if (!applied) {
        nk::core::set_error("Android host window cannot control screen timeout");
        return NK_ERROR_UNSUPPORTED;
    }
    keep_awake_host = enabled ? resource->handle : NK_INVALID_HANDLE;
    return NK_OK;
}

nk_result get_orientation(nk_system_orientation &out_orientation) noexcept {
    auto resource = context_host();
    auto *env = environment();
    auto *bridge = env ? bridge_class(env) : nullptr;
    if (!resource || !env || !bridge)
        return NK_ERROR_UNSUPPORTED;
    const auto method =
        env->GetStaticMethodID(bridge, "systemOrientation", "(Landroid/view/ViewGroup;)I");
    const auto packed = method ? env->CallStaticIntMethod(bridge, method, resource->view_group) : 0;
    env->DeleteLocalRef(bridge);
    if (!method || clear_java_exception(env, "Android orientation bridge is unavailable"))
        return NK_ERROR_UNKNOWN;
    const auto size = out_orientation.struct_size;
    out_orientation = {};
    out_orientation.struct_size = size;
    out_orientation.device = static_cast<nk_orientation>(packed & 0xff);
    out_orientation.display = static_cast<nk_orientation>((packed >> 8) & 0xff);
    return NK_OK;
}

nk_result get_string(nk_system_string_kind kind, std::string &out_value) {
    auto resource = context_host();
    auto *env = environment();
    auto *bridge = env ? bridge_class(env) : nullptr;
    if (!resource || !env || !bridge)
        return NK_ERROR_UNSUPPORTED;
    const auto method = env->GetStaticMethodID(bridge, "systemString",
                                               "(Landroid/view/ViewGroup;I)Ljava/lang/String;");
    if (!method || clear_java_exception(env, "Android system string bridge is unavailable")) {
        env->DeleteLocalRef(bridge);
        return NK_ERROR_UNKNOWN;
    }
    auto value = static_cast<jstring>(
        env->CallStaticObjectMethod(bridge, method, resource->view_group, static_cast<jint>(kind)));
    env->DeleteLocalRef(bridge);
    if (clear_java_exception(env, "Android system string query failed"))
        return NK_ERROR_UNKNOWN;
    if (!value)
        return NK_ERROR_UNSUPPORTED;
    out_value = to_utf8(env, value);
    env->DeleteLocalRef(value);
    return NK_OK;
}

} // namespace nk::core::system_backend

namespace nk::backend {

JNIEnv *android_jni_attach(bool *attached) {
    return attach_environment(attached);
}

void android_jni_detach(bool attached) {
    detach_environment(attached);
}

nk_result mobile_host_set_drop_enabled(nk_handle handle, bool enabled);

nk_result android_vulkan_window(nk_handle handle, ANativeWindow **out_window, bool require_ready) {
    if (!out_window) {
        nk::core::set_error("Android native-window output is required");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    *out_window = nullptr;
    auto resource = surface(handle);
    if (!resource || resource->api != NK_GRAPHICS_VULKAN) {
        nk::core::set_error("handle is not an Android Vulkan surface");
        return NK_ERROR_INVALID_HANDLE;
    }
    if (require_ready && !resource->window) {
        nk::core::set_error("Android Vulkan surface is not ready");
        return NK_ERROR_INVALID_REQUEST;
    }
    *out_window = resource->window;
    return NK_OK;
}

bool android_standard_gamepad(nk_handle handle) {
    return joystick(handle) != nullptr;
}

nk_result android_gamepad_state(nk_handle handle, nk_gamepad_state *out_state) {
    auto resource = joystick(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    if (!out_state || out_state->struct_size < sizeof(*out_state))
        return NK_ERROR_INVALID_ARGUMENT;
    const auto struct_size = out_state->struct_size;
    *out_state = {};
    out_state->struct_size = struct_size;
    std::copy(resource->axes.begin(), resource->axes.end(), out_state->axes);
    std::copy(resource->buttons.begin(), resource->buttons.end(), out_state->buttons);
    return NK_OK;
}

void pump_events() noexcept {}

void shutdown() noexcept {
    nk::core::sensor_backend::shutdown();
    (void)nk::core::haptics_backend::stop_vibration();
    while (!surfaces.empty()) {
        const auto leaf = std::find_if(surfaces.begin(), surfaces.end(), [](const auto &item) {
            return item.second->share_dependents == 0;
        });
        if (leaf == surfaces.end())
            break;
        destroy_surface(leaf->first);
    }
    while (!webviews.empty())
        destroy_webview(webviews.begin()->first);
    for (const auto &[device, resource] : joysticks) {
        (void)device;
        (void)nk::core::haptics_backend::stop_gamepad_rumble(resource->handle);
        nk::core::gamepad_events::disconnect(resource->handle);
        nk::core::handles().erase(resource->handle, nk::core::ResourceType::joystick);
    }
    joysticks.clear();
    if (egl_display != EGL_NO_DISPLAY) {
        eglTerminate(egl_display);
        egl_display = EGL_NO_DISPLAY;
    }
    auto *env = environment();
    if (env) {
        for (auto &[handle, resource] : hosts) {
            mobile_host_set_drop_enabled(handle, false);
            if (resource->view_group)
                env->DeleteGlobalRef(resource->view_group);
        }
    }
    hosts.clear();
    display_orientations.clear();
    last_device_orientation = NK_ORIENTATION_UNKNOWN;
    keep_awake_host = NK_INVALID_HANDLE;
    evaluations.clear();
    navigation_decisions.clear();
    file_dialogs.clear();
    notifications.clear();
}

nk_result mobile_host_attach(const nk_mobile_host_options &options, nk_handle &out_host) {
    if (options.kind != NK_MOBILE_HOST_ANDROID_VIEW_GROUP || !options.platform_context ||
        !options.native_view) {
        nk::core::set_error("Android host requires a JNIEnv and ViewGroup");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    auto *env = reinterpret_cast<JNIEnv *>(options.platform_context);
    auto view = reinterpret_cast<jobject>(options.native_view);
    jclass group_class = env->FindClass("android/view/ViewGroup");
    if (!group_class || clear_java_exception(env, "android.view.ViewGroup is unavailable") ||
        !env->IsInstanceOf(view, group_class)) {
        if (group_class)
            env->DeleteLocalRef(group_class);
        nk::core::set_error("native_view is not an android.view.ViewGroup");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    env->DeleteLocalRef(group_class);
    if (env->GetJavaVM(&java_vm) != JNI_OK) {
        nk::core::set_error("could not retain the Android Java VM");
        return NK_ERROR_UNKNOWN;
    }
    auto resource = std::make_shared<AndroidHost>();
    resource->view_group = env->NewGlobalRef(view);
    if (!resource->view_group) {
        nk::core::set_error("could not retain the Android ViewGroup");
        return NK_ERROR_OUT_OF_MEMORY;
    }
    const auto handle = nk::core::handles().insert(nk::core::ResourceType::mobile_host, resource);
    if (!handle) {
        env->DeleteGlobalRef(resource->view_group);
        resource->view_group = nullptr;
        nk::core::set_error("could not allocate a mobile host handle");
        return NK_ERROR_OUT_OF_MEMORY;
    }
    hosts.emplace(handle, resource);
    resource->handle = handle;
    display_orientations.emplace(handle, NK_ORIENTATION_UNKNOWN);
    if (nk::core::system_keep_awake_held())
        (void)nk::core::system_backend::keep_awake_apply(true);
    out_host = handle;
    return NK_OK;
}

nk_result mobile_host_destroy(nk_handle handle) {
    const auto thread = require_thread();
    if (thread != NK_OK)
        return thread;
    const auto found = hosts.find(handle);
    if (found == hosts.end()) {
        nk::core::set_error("invalid Android mobile host handle");
        return NK_ERROR_INVALID_HANDLE;
    }
    std::vector<nk_handle> children;
    for (;;) {
        const auto leaf =
            std::find_if(surfaces.begin(), surfaces.end(), [handle](const auto &item) {
                return item.second->host == handle && item.second->share_dependents == 0;
            });
        if (leaf == surfaces.end())
            break;
        // A surface that cannot be destroyed now (a frame in flight, retained images) would be
        // found again for ever.
        if (destroy_surface(leaf->first) != NK_OK)
            break;
    }
    for (const auto &[child, resource] : webviews)
        if (resource->host == handle)
            children.push_back(child);
    for (const auto child : children)
        destroy_webview(child);
    mobile_host_set_drop_enabled(handle, false);
    const bool keep_awake_held = nk::core::system_keep_awake_held();
    if (keep_awake_held)
        found->second->lifecycle = NK_MOBILE_LIFECYCLE_BACKGROUND;
    if (keep_awake_held)
        (void)nk::core::system_backend::keep_awake_apply(active_context_host() != nullptr);
    if (auto *env = environment(); env && found->second->view_group)
        env->DeleteGlobalRef(found->second->view_group);
    found->second->view_group = nullptr;
    hosts.erase(found);
    display_orientations.erase(handle);
    nk::core::handles().erase(handle, nk::core::ResourceType::mobile_host);
    return NK_OK;
}

nk_result mobile_host_set_lifecycle(nk_handle handle, nk_mobile_lifecycle_state state) {
    const auto thread = require_thread();
    if (thread != NK_OK)
        return thread;
    auto resource = host(handle);
    if (!resource) {
        nk::core::set_error("invalid Android mobile host handle");
        return NK_ERROR_INVALID_HANDLE;
    }
    if (state < NK_MOBILE_LIFECYCLE_ACTIVE || state > NK_MOBILE_LIFECYCLE_BACKGROUND) {
        nk::core::set_error("invalid mobile lifecycle state");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    resource->lifecycle = state;
    if (state == NK_MOBILE_LIFECYCLE_BACKGROUND)
        (void)nk::core::haptics_backend::stop_vibration();
    auto *env = environment();
    auto *bridge = env ? bridge_class(env) : nullptr;
    if (!env || !bridge)
        return NK_ERROR_UNKNOWN;
    auto method = env->GetStaticMethodID(bridge, "setLifecycle", "(Landroid/view/ViewGroup;I)V");
    if (!method || clear_java_exception(env, "Android lifecycle bridge is unavailable")) {
        env->DeleteLocalRef(bridge);
        return NK_ERROR_UNKNOWN;
    }
    env->CallStaticVoidMethod(bridge, method, resource->view_group, static_cast<jint>(state));
    env->DeleteLocalRef(bridge);
    if (nk::core::system_keep_awake_held())
        (void)nk::core::system_backend::keep_awake_apply(active_context_host() != nullptr);
    return clear_java_exception(env, "Android lifecycle update failed") ? NK_ERROR_UNKNOWN : NK_OK;
}

nk_result mobile_host_dispatch_event(nk_handle handle, const nk_mobile_host_event &event) {
    auto resource = host(handle);
    if (!resource) {
        nk::core::set_error("invalid Android mobile host handle");
        return NK_ERROR_INVALID_HANDLE;
    }
    if (event.kind != NK_MOBILE_HOST_EVENT_ANDROID_INTENT || !event.platform_context ||
        !event.native_event) {
        nk::core::set_error("Android host event requires a JNIEnv and Intent");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    auto *env = reinterpret_cast<JNIEnv *>(event.platform_context);
    auto intent = reinterpret_cast<jobject>(event.native_event);
    auto *bridge = bridge_class(env);
    if (!bridge)
        return NK_ERROR_UNKNOWN;
    auto method = env->GetStaticMethodID(bridge, "dispatchIntent",
                                         "(Landroid/view/ViewGroup;JLandroid/content/Intent;)Z");
    const auto handled =
        method && env->CallStaticBooleanMethod(bridge, method, resource->view_group,
                                               static_cast<jlong>(handle), intent);
    env->DeleteLocalRef(bridge);
    if (!method || clear_java_exception(env, "Android intent dispatch failed"))
        return NK_ERROR_UNKNOWN;
    return handled ? NK_OK : NK_ERROR_UNSUPPORTED;
}

nk_result mobile_host_set_drop_enabled(nk_handle handle, bool enabled) {
    auto resource = host(handle);
    if (!resource) {
        nk::core::set_error("invalid Android mobile host handle");
        return NK_ERROR_INVALID_HANDLE;
    }
    auto *env = environment();
    auto *bridge = env ? bridge_class(env) : nullptr;
    if (!env || !bridge)
        return NK_ERROR_UNKNOWN;
    auto method = env->GetStaticMethodID(bridge, "setDropEnabled", "(Landroid/view/ViewGroup;JZ)V");
    if (method)
        env->CallStaticVoidMethod(bridge, method, resource->view_group, static_cast<jlong>(handle),
                                  enabled ? JNI_TRUE : JNI_FALSE);
    env->DeleteLocalRef(bridge);
    if (!method || clear_java_exception(env, "Android drop configuration failed"))
        return NK_ERROR_UNKNOWN;
    return NK_OK;
}

} // namespace nk::backend

namespace nk::core::sensor_backend {

nk_result list(std::vector<SensorBackendDescriptor> &out) noexcept {
    out.clear();
    constexpr nk_sensor_type types[] = {NK_SENSOR_ACCELEROMETER,       NK_SENSOR_GYROSCOPE,
                                        NK_SENSOR_MAGNETOMETER,        NK_SENSOR_GRAVITY,
                                        NK_SENSOR_LINEAR_ACCELERATION, NK_SENSOR_ROTATION_VECTOR};
    for (const auto type : types) {
        const auto native_type = android_sensor_type(type);
        if (!native_type)
            continue;
        jvalue argument{};
        argument.i = native_type;
        bool available = false;
        if (!java_boolean("sensorAvailable", "(I)Z", &argument, &available))
            return NK_ERROR_UNKNOWN;
        if (!available)
            continue;
        const auto count = (type == NK_SENSOR_ROTATION_VECTOR) ? 4u : 3u;
        out.push_back({type, count, 1000000ULL, 100000000ULL,
                       type == NK_SENSOR_MAGNETOMETER ? 2000.0f : 100.0f});
    }
    return NK_OK;
}

nk_result start(nk_sensor sensor, nk_sensor_type type, const nk_sensor_options &options) noexcept {
    const auto native_type = android_sensor_type(type);
    if (!native_type)
        return NK_ERROR_UNSUPPORTED;
    jvalue arguments[4]{};
    arguments[0].j = static_cast<jlong>(sensor);
    arguments[1].i = native_type;
    arguments[2].j = static_cast<jlong>(options.sample_interval_ns);
    arguments[3].j = static_cast<jlong>(options.maximum_batch_latency_ns);
    bool started = false;
    if (!java_boolean("startSensor", "(JIJJ)Z", arguments, &started))
        return NK_ERROR_UNKNOWN;
    return started ? NK_OK : NK_ERROR_UNSUPPORTED;
}

nk_result stop(nk_sensor sensor) noexcept {
    jvalue argument{};
    argument.j = static_cast<jlong>(sensor);
    bool stopped = false;
    if (!java_boolean("stopSensor", "(J)Z", &argument, &stopped))
        return NK_ERROR_UNKNOWN;
    return stopped ? NK_OK : NK_ERROR_UNSUPPORTED;
}

nk_result request_permission(nk_request_id request) noexcept {
    sensor_permission_complete(request, NK_OK, NK_SENSOR_PERMISSION_NOT_REQUIRED);
    return NK_OK;
}

void shutdown() noexcept {
    auto *env = environment();
    if (!env)
        return;
    auto *bridge = bridge_class(env);
    if (!bridge)
        return;
    const auto method = env->GetStaticMethodID(bridge, "stopAllSensors", "()V");
    if (method)
        env->CallStaticVoidMethod(bridge, method);
    env->DeleteLocalRef(bridge);
    clear_java_exception(env, "Android sensor shutdown failed");
}

} // namespace nk::core::sensor_backend

namespace nk::core::haptics_backend {

nk_result vibrate(const nk_haptic_vibration &options) noexcept {
    jvalue arguments[3]{};
    arguments[0].i = static_cast<jint>(options.period_ms);
    arguments[1].i = static_cast<jint>(options.duration_ms);
    arguments[2].f = options.intensity;
    bool accepted = false;
    if (!java_boolean("vibrate", "(IIF)Z", arguments, &accepted))
        return NK_ERROR_UNKNOWN;
    return accepted ? NK_OK : NK_ERROR_UNSUPPORTED;
}

nk_result stop_vibration() noexcept {
    bool accepted = false;
    if (!java_boolean("stopVibration", "()Z", nullptr, &accepted))
        return NK_ERROR_UNKNOWN;
    return accepted ? NK_OK : NK_ERROR_UNSUPPORTED;
}

nk_result gamepad_rumble(nk_joystick handle, const nk_gamepad_rumble_options &options) noexcept {
    const auto resource = joystick(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    jvalue arguments[4]{};
    arguments[0].i = resource->device_id;
    arguments[1].f = options.low_frequency;
    arguments[2].f = options.high_frequency;
    arguments[3].i = static_cast<jint>(options.duration_ms);
    bool accepted = false;
    if (!java_boolean("rumbleGamepad", "(IFFI)Z", arguments, &accepted))
        return NK_ERROR_UNKNOWN;
    return accepted ? NK_OK : NK_ERROR_UNSUPPORTED;
}

nk_result stop_gamepad_rumble(nk_joystick handle) noexcept {
    const auto resource = joystick(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    jvalue argument{};
    argument.i = resource->device_id;
    bool accepted = false;
    if (!java_boolean("stopGamepadRumble", "(I)Z", &argument, &accepted))
        return NK_ERROR_UNKNOWN;
    return accepted ? NK_OK : NK_ERROR_UNSUPPORTED;
}

} // namespace nk::core::haptics_backend

extern "C" {

nk_capabilities NK_CALL nk_get_capabilities(void) {
    return NK_CAP_MOBILE_HOST | NK_CAP_WEBVIEW | NK_CAP_CLIPBOARD | NK_CAP_DRAG_DROP |
           NK_CAP_SHELL | NK_CAP_SYSTEM_APPEARANCE | NK_CAP_NOTIFICATION | NK_CAP_RESOURCE_SHARING |
           NK_CAP_RESOURCE_IO | NK_CAP_OPENGL_ES_SURFACE | NK_CAP_VULKAN_SURFACE | NK_CAP_INPUT |
           NK_CAP_JOYSTICK | NK_CAP_ACCESSIBILITY | NK_CAP_SYSTEM_INFO | NK_CAP_APPLICATION_PATH |
           NK_CAP_APPLICATION_STORAGE | NK_CAP_SYSTEM_FONTS | NK_CAP_KEEP_AWAKE |
           NK_CAP_DEVICE_ORIENTATION | NK_CAP_DISPLAY_ORIENTATION | NK_CAP_SURFACE_FRAME_CALLBACK |
           NK_CAP_SENSORS | NK_CAP_HAPTICS | NK_CAP_GAMEPAD_RUMBLE |
           nk::core::optional_capabilities();
}

nk_result NK_CALL nk_shell_open_url(const char *url) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    if (!url || !*url) {
        nk::core::set_error("URL must not be empty");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    auto host_resource = context_host();
    if (!host_resource) {
        nk::core::set_error("Android URL opening requires an attached mobile host");
        return NK_ERROR_UNSUPPORTED;
    }
    auto *env = environment();
    auto *bridge = env ? bridge_class(env) : nullptr;
    if (!env || !bridge)
        return NK_ERROR_UNKNOWN;
    auto method =
        env->GetStaticMethodID(bridge, "openUrl", "(Landroid/view/ViewGroup;Ljava/lang/String;)I");
    auto value = from_utf8(env, url);
    const auto result =
        method ? env->CallStaticIntMethod(bridge, method, host_resource->view_group, value)
               : static_cast<jint>(NK_ERROR_UNKNOWN);
    if (value)
        env->DeleteLocalRef(value);
    env->DeleteLocalRef(bridge);
    if (!method || clear_java_exception(env, "Android URL opening failed"))
        return NK_ERROR_UNKNOWN;
    if (result != NK_OK)
        nk::core::set_error(result == NK_ERROR_INVALID_ARGUMENT
                                ? "URL is invalid"
                                : "no Android activity could open the URL");
    return result;
}

nk_result NK_CALL nk_shell_open_resource(const nk_resource *resource) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    if (const auto valid = validate_resources(resource, resource ? 1u : 0u, false); valid != NK_OK)
        return valid;
    auto host_resource = context_host();
    if (!host_resource)
        return NK_ERROR_UNSUPPORTED;
    auto *env = environment();
    auto *bridge = env ? bridge_class(env) : nullptr;
    if (!env || !bridge)
        return NK_ERROR_UNKNOWN;
    auto method = env->GetStaticMethodID(
        bridge, "openResource", "(Landroid/view/ViewGroup;Ljava/lang/String;Ljava/lang/String;)I");
    auto uri = from_utf8(env, resource->uri);
    auto mime = from_utf8(env, resource->mime_type);
    const auto result =
        method ? env->CallStaticIntMethod(bridge, method, host_resource->view_group, uri, mime)
               : static_cast<jint>(NK_ERROR_UNKNOWN);
    if (mime)
        env->DeleteLocalRef(mime);
    if (uri)
        env->DeleteLocalRef(uri);
    env->DeleteLocalRef(bridge);
    if (!method || clear_java_exception(env, "Android resource opening failed"))
        return NK_ERROR_UNKNOWN;
    return result;
}

nk_result NK_CALL nk_share(const nk_share_options *options) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    if (!options || options->struct_size < sizeof(nk_share_options)) {
        nk::core::set_error("invalid share options");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    if (options->flags != 0) {
        nk::core::set_error("share option flags are reserved and must be zero");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    if (!options->text && options->resource_count == 0) {
        nk::core::set_error("share options must contain text or resources");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    if (const auto valid = validate_resources(options->resources, options->resource_count, true);
        valid != NK_OK)
        return valid;
    auto host_resource = context_host();
    if (!host_resource)
        return NK_ERROR_UNSUPPORTED;
    auto *env = environment();
    auto *bridge = env ? bridge_class(env) : nullptr;
    if (!env || !bridge)
        return NK_ERROR_UNKNOWN;
    auto method = env->GetStaticMethodID(
        bridge, "share",
        "(Landroid/view/ViewGroup;Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;[Ljava/"
        "lang/String;[Ljava/lang/String;)I");
    auto title = from_utf8(env, options->title);
    auto text = from_utf8(env, options->text);
    auto uris =
        resource_strings(env, options->resources, options->resource_count, &nk_resource::uri);
    auto mimes =
        resource_strings(env, options->resources, options->resource_count, &nk_resource::mime_type);
    auto names = resource_strings(env, options->resources, options->resource_count,
                                  &nk_resource::display_name);
    const auto result = method ? env->CallStaticIntMethod(bridge, method, host_resource->view_group,
                                                          title, text, uris, mimes, names)
                               : static_cast<jint>(NK_ERROR_UNKNOWN);
    if (names)
        env->DeleteLocalRef(names);
    if (mimes)
        env->DeleteLocalRef(mimes);
    if (uris)
        env->DeleteLocalRef(uris);
    if (text)
        env->DeleteLocalRef(text);
    if (title)
        env->DeleteLocalRef(title);
    env->DeleteLocalRef(bridge);
    if (!method || clear_java_exception(env, "Android sharing failed"))
        return NK_ERROR_UNKNOWN;
    return result;
}

nk_result NK_CALL nk_system_directory(nk_system_directory_kind kind, char *buffer,
                                      uint32_t *inout_size) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    auto host_resource = context_host();
    if (!host_resource)
        return NK_ERROR_UNSUPPORTED;
    auto *env = environment();
    auto *bridge = env ? bridge_class(env) : nullptr;
    if (!env || !bridge)
        return NK_ERROR_UNKNOWN;
    auto method = env->GetStaticMethodID(bridge, "systemDirectory",
                                         "(Landroid/view/ViewGroup;I)Ljava/lang/String;");
    auto value = method ? static_cast<jstring>(env->CallStaticObjectMethod(
                              bridge, method, host_resource->view_group, static_cast<jint>(kind)))
                        : nullptr;
    env->DeleteLocalRef(bridge);
    if (!method || clear_java_exception(env, "Android directory lookup failed"))
        return NK_ERROR_UNKNOWN;
    if (!value) {
        nk::core::set_error("system directory is unavailable on Android");
        return NK_ERROR_UNSUPPORTED;
    }
    const auto text = to_utf8(env, value);
    env->DeleteLocalRef(value);
    return copy_string_result(text, buffer, inout_size);
}

nk_result NK_CALL nk_system_locale(char *buffer, uint32_t *inout_size) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    auto host_resource = context_host();
    if (!host_resource)
        return NK_ERROR_UNSUPPORTED;
    auto *env = environment();
    auto *bridge = env ? bridge_class(env) : nullptr;
    if (!env || !bridge)
        return NK_ERROR_UNKNOWN;
    auto method = env->GetStaticMethodID(bridge, "systemLocale",
                                         "(Landroid/view/ViewGroup;)Ljava/lang/String;");
    auto value = method ? static_cast<jstring>(env->CallStaticObjectMethod(
                              bridge, method, host_resource->view_group))
                        : nullptr;
    env->DeleteLocalRef(bridge);
    if (!method || clear_java_exception(env, "Android locale lookup failed") || !value)
        return NK_ERROR_UNKNOWN;
    const auto text = to_utf8(env, value);
    env->DeleteLocalRef(value);
    return copy_string_result(text, buffer, inout_size);
}

nk_result NK_CALL nk_system_get_appearance(nk_system_appearance *appearance) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    if (!appearance || appearance->struct_size < sizeof(nk_system_appearance)) {
        nk::core::set_error("appearance output is missing or too small");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    auto host_resource = context_host();
    if (!host_resource)
        return NK_ERROR_UNSUPPORTED;
    auto *env = environment();
    auto *bridge = env ? bridge_class(env) : nullptr;
    if (!env || !bridge)
        return NK_ERROR_UNKNOWN;
    auto method = env->GetStaticMethodID(bridge, "systemAppearance", "(Landroid/view/ViewGroup;)I");
    const auto value =
        method ? env->CallStaticIntMethod(bridge, method, host_resource->view_group) : 0;
    env->DeleteLocalRef(bridge);
    if (!method || clear_java_exception(env, "Android appearance lookup failed"))
        return NK_ERROR_UNKNOWN;
    appearance->color_scheme = static_cast<uint32_t>(value & 0xff);
    appearance->high_contrast = (value & 0x100) != 0;
    appearance->text_scale = static_cast<float>((value >> 16) & 0xffff) / 100.0f;
    return NK_OK;
}

nk_result NK_CALL nk_clipboard_set_text(const char *text) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    if (!text) {
        nk::core::set_error("clipboard text must not be null");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    auto host_resource = context_host();
    if (!host_resource) {
        nk::core::set_error("Android clipboard access requires an attached mobile host");
        return NK_ERROR_UNSUPPORTED;
    }
    auto *env = environment();
    auto *bridge = env ? bridge_class(env) : nullptr;
    if (!env || !bridge)
        return NK_ERROR_UNKNOWN;
    auto method = env->GetStaticMethodID(bridge, "setClipboardText",
                                         "(Landroid/view/ViewGroup;Ljava/lang/String;)Z");
    auto value = from_utf8(env, text);
    const auto accepted =
        method && env->CallStaticBooleanMethod(bridge, method, host_resource->view_group, value);
    if (value)
        env->DeleteLocalRef(value);
    env->DeleteLocalRef(bridge);
    if (!method || clear_java_exception(env, "Android clipboard write failed") || !accepted) {
        nk::core::set_error("Android rejected clipboard text");
        return NK_ERROR_UNKNOWN;
    }
    return NK_OK;
}

nk_result NK_CALL nk_clipboard_read_text(nk_request_id *out_request) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    if (!out_request) {
        nk::core::set_error("clipboard request output is null");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    auto host_resource = context_host();
    if (!host_resource) {
        nk::core::set_error("Android clipboard access requires an attached mobile host");
        return NK_ERROR_UNSUPPORTED;
    }
    auto *env = environment();
    auto *bridge = env ? bridge_class(env) : nullptr;
    if (!env || !bridge)
        return NK_ERROR_UNKNOWN;
    auto method = env->GetStaticMethodID(bridge, "clipboardText",
                                         "(Landroid/view/ViewGroup;)Ljava/lang/String;");
    auto value = method ? static_cast<jstring>(env->CallStaticObjectMethod(
                              bridge, method, host_resource->view_group))
                        : nullptr;
    env->DeleteLocalRef(bridge);
    if (!method || clear_java_exception(env, "Android clipboard read failed"))
        return NK_ERROR_UNKNOWN;
    const bool has_value = value != nullptr;
    const auto text = to_utf8(env, value);
    if (value)
        env->DeleteLocalRef(value);
    const auto request = nk::core::next_request_id();
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_CLIPBOARD_TEXT_COMPLETE;
    event.request_id = request;
    if (has_value)
        event.data = bytes(text.c_str());
    const auto queued = nk::core::push_event(std::move(event));
    if (queued != NK_OK)
        return queued;
    *out_request = request;
    return NK_OK;
}

nk_result NK_CALL nk_clipboard_set_resources(const nk_resource *resources,
                                             uint32_t resource_count) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    if (const auto valid = validate_resources(resources, resource_count, false); valid != NK_OK)
        return valid;
    auto host_resource = context_host();
    if (!host_resource)
        return NK_ERROR_UNSUPPORTED;
    auto *env = environment();
    auto *bridge = env ? bridge_class(env) : nullptr;
    if (!env || !bridge)
        return NK_ERROR_UNKNOWN;
    auto method = env->GetStaticMethodID(
        bridge, "setClipboardResources",
        "(Landroid/view/ViewGroup;[Ljava/lang/String;[Ljava/lang/String;[Ljava/lang/String;)Z");
    auto uris = resource_strings(env, resources, resource_count, &nk_resource::uri);
    auto mimes = resource_strings(env, resources, resource_count, &nk_resource::mime_type);
    auto names = resource_strings(env, resources, resource_count, &nk_resource::display_name);
    const auto accepted =
        method &&
        env->CallStaticBooleanMethod(bridge, method, host_resource->view_group, uris, mimes, names);
    if (names)
        env->DeleteLocalRef(names);
    if (uris)
        env->DeleteLocalRef(uris);
    if (mimes)
        env->DeleteLocalRef(mimes);
    env->DeleteLocalRef(bridge);
    if (!method || clear_java_exception(env, "Android resource clipboard write failed") ||
        !accepted)
        return NK_ERROR_UNKNOWN;
    return NK_OK;
}

nk_result NK_CALL nk_clipboard_read_resources(nk_request_id *out_request) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    if (!out_request)
        return NK_ERROR_INVALID_ARGUMENT;
    auto host_resource = context_host();
    if (!host_resource)
        return NK_ERROR_UNSUPPORTED;
    auto *env = environment();
    auto *bridge = env ? bridge_class(env) : nullptr;
    if (!env || !bridge)
        return NK_ERROR_UNKNOWN;
    auto method = env->GetStaticMethodID(bridge, "clipboardResources",
                                         "(Landroid/view/ViewGroup;)[Ljava/lang/String;");
    auto values = method ? static_cast<jobjectArray>(env->CallStaticObjectMethod(
                               bridge, method, host_resource->view_group))
                         : nullptr;
    env->DeleteLocalRef(bridge);
    if (!method || clear_java_exception(env, "Android resource clipboard read failed"))
        return NK_ERROR_UNKNOWN;
    std::vector<ResourceValue> resources;
    const auto value_count = values ? env->GetArrayLength(values) : 0;
    const auto count = value_count / 3;
    resources.reserve(static_cast<std::size_t>(count));
    for (jsize index = 0; index < count; ++index) {
        auto value = static_cast<jstring>(env->GetObjectArrayElement(values, index * 3));
        auto mime = static_cast<jstring>(env->GetObjectArrayElement(values, index * 3 + 1));
        auto name = static_cast<jstring>(env->GetObjectArrayElement(values, index * 3 + 2));
        ResourceValue resource;
        resource.uri = to_utf8(env, value);
        resource.mime_type = to_utf8(env, mime);
        resource.display_name = to_utf8(env, name);
        resource.flags = NK_RESOURCE_READABLE;
        resources.push_back(std::move(resource));
        if (name)
            env->DeleteLocalRef(name);
        if (mime)
            env->DeleteLocalRef(mime);
        if (value)
            env->DeleteLocalRef(value);
    }
    if (values)
        env->DeleteLocalRef(values);
    const auto request = nk::core::next_request_id();
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_CLIPBOARD_RESOURCES_COMPLETE;
    event.request_id = request;
    event.data = resource_payload(false, resources);
    const auto queued = nk::core::push_event(std::move(event));
    if (queued != NK_OK)
        return queued;
    *out_request = request;
    return NK_OK;
}

nk_result NK_CALL nk_resource_open(const nk_resource *resource, uint32_t flags,
                                   nk_handle *out_stream) {
    return nk::core::result_boundary(
        "unexpected error while opening Android resource", [&]() -> nk_result {
            if (const auto thread = require_thread(); thread != NK_OK)
                return thread;
            if (!resource || resource->struct_size < sizeof(nk_resource) || !resource->uri ||
                !*resource->uri || !out_stream ||
                (flags & (NK_RESOURCE_OPEN_READ | NK_RESOURCE_OPEN_WRITE)) == 0 ||
                (flags & ~(NK_RESOURCE_OPEN_READ | NK_RESOURCE_OPEN_WRITE |
                           NK_RESOURCE_OPEN_CREATE | NK_RESOURCE_OPEN_TRUNCATE)) != 0 ||
                ((flags & (NK_RESOURCE_OPEN_CREATE | NK_RESOURCE_OPEN_TRUNCATE)) != 0 &&
                 (flags & NK_RESOURCE_OPEN_WRITE) == 0)) {
                nk::core::set_error("resource open arguments are invalid");
                return NK_ERROR_INVALID_ARGUMENT;
            }
            auto host_resource = context_host();
            if (!host_resource) {
                nk::core::set_error("Android resource opening requires an attached mobile host");
                return NK_ERROR_UNSUPPORTED;
            }
            auto *env = environment();
            auto *bridge = env ? bridge_class(env) : nullptr;
            if (!env || !bridge)
                return NK_ERROR_UNKNOWN;
            auto method = env->GetStaticMethodID(bridge, "openResourceFd",
                                                 "(Landroid/view/ViewGroup;Ljava/lang/String;I)I");
            auto uri = from_utf8(env, resource->uri);
            const auto fd =
                method ? env->CallStaticIntMethod(bridge, method, host_resource->view_group, uri,
                                                  static_cast<jint>(flags))
                       : -1;
            if (uri)
                env->DeleteLocalRef(uri);
            env->DeleteLocalRef(bridge);
            if (!method || clear_java_exception(env, "Android resource provider open failed") ||
                fd < 0) {
                nk::core::set_error("Android could not open the resource URI");
                return NK_ERROR_UNKNOWN;
            }
            auto stream = std::make_shared<AndroidResourceStream>();
            stream->fd = fd;
            if (flags & NK_RESOURCE_OPEN_READ)
                stream->flags |= NK_RESOURCE_STREAM_READABLE;
            if (flags & NK_RESOURCE_OPEN_WRITE)
                stream->flags |= NK_RESOURCE_STREAM_WRITABLE;
            if (::lseek(fd, 0, SEEK_CUR) >= 0)
                stream->flags |= NK_RESOURCE_STREAM_SEEKABLE;
            const auto handle =
                nk::core::handles().insert(nk::core::ResourceType::resource_stream, stream);
            if (!handle) {
                nk::core::set_error("could not allocate Android resource stream handle");
                return NK_ERROR_OUT_OF_MEMORY;
            }
            *out_stream = handle;
            return NK_OK;
        });
}

nk_result NK_CALL nk_resource_get_persisted_access(const nk_resource *resource,
                                                   uint32_t *out_flags) {
    return nk::core::result_boundary(
        "unexpected error while querying persisted URI access", [&]() -> nk_result {
            if (const auto thread = require_thread(); thread != NK_OK)
                return thread;
            if (!resource || resource->struct_size < sizeof(nk_resource) || !resource->uri ||
                !*resource->uri || !out_flags) {
                nk::core::set_error("persisted resource access arguments are invalid");
                return NK_ERROR_INVALID_ARGUMENT;
            }
            auto host_resource = context_host();
            if (!host_resource)
                return NK_ERROR_UNSUPPORTED;
            auto *env = environment();
            auto *bridge = env ? bridge_class(env) : nullptr;
            if (!env || !bridge)
                return NK_ERROR_UNKNOWN;
            auto method = env->GetStaticMethodID(bridge, "persistedResourceAccess",
                                                 "(Landroid/view/ViewGroup;Ljava/lang/String;)I");
            auto uri = from_utf8(env, resource->uri);
            const auto flags =
                method ? env->CallStaticIntMethod(bridge, method, host_resource->view_group, uri)
                       : NK_ERROR_UNKNOWN;
            if (uri)
                env->DeleteLocalRef(uri);
            env->DeleteLocalRef(bridge);
            if (!method || clear_java_exception(env, "Android persisted URI query failed"))
                return NK_ERROR_UNKNOWN;
            if (flags < 0) {
                nk::core::set_error(flags == NK_ERROR_UNSUPPORTED
                                        ? "Android URI access cannot be persisted"
                                        : "Android persisted URI query failed");
                return flags;
            }
            *out_flags = static_cast<uint32_t>(flags);
            return NK_OK;
        });
}

nk_result NK_CALL nk_resource_set_persisted_access(const nk_resource *resource,
                                                   uint32_t access_flags, uint32_t *out_flags) {
    return nk::core::result_boundary(
        "unexpected error while updating persisted URI access", [&]() -> nk_result {
            if (const auto thread = require_thread(); thread != NK_OK)
                return thread;
            if (!resource || resource->struct_size < sizeof(nk_resource) || !resource->uri ||
                !*resource->uri || !out_flags ||
                (access_flags & ~(NK_RESOURCE_READABLE | NK_RESOURCE_WRITABLE)) != 0) {
                nk::core::set_error("persisted resource access arguments are invalid");
                return NK_ERROR_INVALID_ARGUMENT;
            }
            auto host_resource = context_host();
            if (!host_resource)
                return NK_ERROR_UNSUPPORTED;
            auto *env = environment();
            auto *bridge = env ? bridge_class(env) : nullptr;
            if (!env || !bridge)
                return NK_ERROR_UNKNOWN;
            auto method = env->GetStaticMethodID(bridge, "setPersistedResourceAccess",
                                                 "(Landroid/view/ViewGroup;Ljava/lang/String;I)I");
            auto uri = from_utf8(env, resource->uri);
            const auto flags =
                method ? env->CallStaticIntMethod(bridge, method, host_resource->view_group, uri,
                                                  static_cast<jint>(access_flags))
                       : NK_ERROR_UNKNOWN;
            if (uri)
                env->DeleteLocalRef(uri);
            env->DeleteLocalRef(bridge);
            if (!method || clear_java_exception(env, "Android persisted URI update failed"))
                return NK_ERROR_UNKNOWN;
            if (flags < 0) {
                nk::core::set_error(flags == NK_ERROR_UNSUPPORTED
                                        ? "Android URI access cannot be persisted"
                                        : "Android persisted URI update failed");
                return flags;
            }
            *out_flags = static_cast<uint32_t>(flags);
            return NK_OK;
        });
}

nk_result NK_CALL nk_resource_stream_info_get(nk_handle handle, nk_resource_stream_info *out_info) {
    if (!out_info || out_info->struct_size < sizeof(nk_resource_stream_info)) {
        nk::core::set_error("resource stream info output is invalid");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    auto stream = resource_stream(handle);
    if (!stream) {
        nk::core::set_error("invalid Android resource stream handle");
        return NK_ERROR_INVALID_HANDLE;
    }
    std::lock_guard lock(stream->mutex);
    struct stat status {};
    out_info->flags = stream->flags;
    out_info->size = UINT64_MAX;
    if (::fstat(stream->fd, &status) == 0 && S_ISREG(status.st_mode) && status.st_size >= 0) {
        out_info->size = static_cast<uint64_t>(status.st_size);
        out_info->flags |= NK_RESOURCE_STREAM_SIZE_KNOWN;
    }
    return NK_OK;
}

nk_result NK_CALL nk_resource_read(nk_handle handle, void *buffer, uint64_t size,
                                   uint64_t *out_read) {
    if ((!buffer && size) || !out_read || size > static_cast<uint64_t>(SSIZE_MAX)) {
        nk::core::set_error("resource read arguments are invalid");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    auto stream = resource_stream(handle);
    if (!stream) {
        nk::core::set_error("invalid Android resource stream handle");
        return NK_ERROR_INVALID_HANDLE;
    }
    if (!(stream->flags & NK_RESOURCE_STREAM_READABLE)) {
        nk::core::set_error("Android resource stream is not readable");
        return NK_ERROR_UNSUPPORTED;
    }
    std::lock_guard lock(stream->mutex);
    ssize_t count = 0;
    do {
        count = ::read(stream->fd, buffer, static_cast<std::size_t>(size));
    } while (count < 0 && errno == EINTR);
    if (count < 0) {
        nk::core::set_error("Android resource read failed");
        return NK_ERROR_UNKNOWN;
    }
    *out_read = static_cast<uint64_t>(count);
    return NK_OK;
}

nk_result NK_CALL nk_resource_write(nk_handle handle, const void *buffer, uint64_t size,
                                    uint64_t *out_written) {
    if ((!buffer && size) || !out_written || size > static_cast<uint64_t>(SSIZE_MAX)) {
        nk::core::set_error("resource write arguments are invalid");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    auto stream = resource_stream(handle);
    if (!stream) {
        nk::core::set_error("invalid Android resource stream handle");
        return NK_ERROR_INVALID_HANDLE;
    }
    if (!(stream->flags & NK_RESOURCE_STREAM_WRITABLE)) {
        nk::core::set_error("Android resource stream is not writable");
        return NK_ERROR_UNSUPPORTED;
    }
    std::lock_guard lock(stream->mutex);
    ssize_t count = 0;
    do {
        count = ::write(stream->fd, buffer, static_cast<std::size_t>(size));
    } while (count < 0 && errno == EINTR);
    if (count < 0) {
        nk::core::set_error("Android resource write failed");
        return NK_ERROR_UNKNOWN;
    }
    *out_written = static_cast<uint64_t>(count);
    return NK_OK;
}

nk_result NK_CALL nk_resource_seek(nk_handle handle, int64_t offset, nk_seek_origin origin,
                                   uint64_t *out_position) {
    if (!out_position || origin > NK_SEEK_END) {
        nk::core::set_error("resource seek arguments are invalid");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    auto stream = resource_stream(handle);
    if (!stream) {
        nk::core::set_error("invalid Android resource stream handle");
        return NK_ERROR_INVALID_HANDLE;
    }
    if (!(stream->flags & NK_RESOURCE_STREAM_SEEKABLE)) {
        nk::core::set_error("Android resource stream is not seekable");
        return NK_ERROR_UNSUPPORTED;
    }
    const int whence = origin == NK_SEEK_START     ? SEEK_SET
                       : origin == NK_SEEK_CURRENT ? SEEK_CUR
                                                   : SEEK_END;
    std::lock_guard lock(stream->mutex);
    const auto position = ::lseek(stream->fd, static_cast<off_t>(offset), whence);
    if (position < 0) {
        nk::core::set_error("Android resource seek failed");
        return errno == ESPIPE ? NK_ERROR_UNSUPPORTED : NK_ERROR_UNKNOWN;
    }
    *out_position = static_cast<uint64_t>(position);
    return NK_OK;
}

nk_result NK_CALL nk_resource_close(nk_handle handle) {
    if (!nk::core::handles().erase(handle, nk::core::ResourceType::resource_stream)) {
        nk::core::set_error("invalid Android resource stream handle");
        return NK_ERROR_INVALID_HANDLE;
    }
    return NK_OK;
}

nk_result NK_CALL nk_resource_commit(nk_handle handle, nk_request_id *out_request) {
    if (!out_request) {
        nk::core::set_error("resource commit output is null");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    auto stream = resource_stream(handle);
    if (!stream) {
        nk::core::set_error("invalid Android resource stream handle");
        return NK_ERROR_INVALID_HANDLE;
    }
    nk_result result = NK_OK;
    {
        std::lock_guard lock(stream->mutex);
        if (!(stream->flags & NK_RESOURCE_STREAM_WRITABLE))
            result = NK_ERROR_UNSUPPORTED;
        else if (::fsync(stream->fd) != 0)
            result = NK_ERROR_UNKNOWN;
    }
    *out_request = nk::core::next_request_id();
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_RESOURCE_COMMIT_COMPLETE;
    event.request_id = *out_request;
    event.source = handle;
    event.result = result;
    return nk::core::push_event(std::move(event));
}

nk_result NK_CALL nk_dialog_open_resource(nk_handle parent, const nk_file_dialog_options *options,
                                          nk_request_id *out_request) {
    return start_file_dialog(NK_DIALOG_OPEN_RESOURCE, parent, options, out_request);
}

nk_result NK_CALL nk_dialog_save_resource(nk_handle parent, const nk_file_dialog_options *options,
                                          nk_request_id *out_request) {
    return start_file_dialog(NK_DIALOG_SAVE_RESOURCE, parent, options, out_request);
}

nk_result NK_CALL nk_dialog_select_resource_directory(nk_handle parent,
                                                      const nk_file_dialog_options *options,
                                                      nk_request_id *out_request) {
    return start_file_dialog(NK_DIALOG_SELECT_RESOURCE_DIRECTORY, parent, options, out_request);
}

nk_result NK_CALL nk_dialog_cancel(nk_request_id request) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    const auto found = file_dialogs.find(request);
    if (found == file_dialogs.end()) {
        nk::core::set_error("invalid Android file dialog request");
        return NK_ERROR_INVALID_REQUEST;
    }
    const auto dialog = found->second;
    file_dialogs.erase(found);
    auto *env = environment();
    auto *bridge = env ? bridge_class(env) : nullptr;
    if (bridge) {
        auto method = env->GetStaticMethodID(bridge, "cancelFileDialog", "(J)V");
        if (method)
            env->CallStaticVoidMethod(bridge, method, static_cast<jlong>(request));
        env->DeleteLocalRef(bridge);
        clear_java_exception(env, "Android file dialog cancellation failed");
    }
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_DIALOG_RESOURCES_COMPLETE;
    event.flags = dialog.operation;
    event.request_id = request;
    event.data = resource_payload(false, {});
    return nk::core::push_event(std::move(event));
}

nk_result NK_CALL nk_notification_show(const nk_notification_options *options,
                                       nk_request_id *out_request) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    if (!options || options->struct_size < sizeof(nk_notification_options) || !out_request ||
        !options->title || !*options->title) {
        nk::core::set_error("invalid notification options");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    auto host_resource = context_host();
    if (!host_resource) {
        nk::core::set_error("Android notifications require an attached mobile host");
        return NK_ERROR_UNSUPPORTED;
    }
    auto *env = environment();
    auto *bridge = env ? bridge_class(env) : nullptr;
    if (!env || !bridge)
        return NK_ERROR_UNKNOWN;
    auto method = env->GetStaticMethodID(
        bridge, "showNotification",
        "(Landroid/view/ViewGroup;JILjava/lang/String;Ljava/lang/String;I)Z");
    auto title = from_utf8(env, options->title);
    auto body = from_utf8(env, options->body);
    const auto request = nk::core::next_request_id();
    notifications.emplace(request, false);
    const auto timeout = options->timeout_ms > static_cast<uint32_t>(INT_MAX)
                             ? INT_MAX
                             : static_cast<jint>(options->timeout_ms);
    const auto started =
        method && env->CallStaticBooleanMethod(
                      bridge, method, host_resource->view_group, static_cast<jlong>(request),
                      static_cast<jint>(options->flags), title, body, timeout);
    if (body)
        env->DeleteLocalRef(body);
    if (title)
        env->DeleteLocalRef(title);
    env->DeleteLocalRef(bridge);
    if (!method || clear_java_exception(env, "Android notification launch failed") || !started) {
        notifications.erase(request);
        nk::core::set_error("Android could not start notification delivery");
        return NK_ERROR_UNKNOWN;
    }
    *out_request = request;
    return NK_OK;
}

nk_result NK_CALL nk_notification_close(nk_request_id request) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    const auto found = notifications.find(request);
    if (!request || found == notifications.end()) {
        nk::core::set_error("invalid or completed Android notification request");
        return NK_ERROR_INVALID_REQUEST;
    }
    notifications.erase(found);
    if (auto host_resource = context_host()) {
        auto *env = environment();
        auto *bridge = env ? bridge_class(env) : nullptr;
        if (bridge) {
            auto method =
                env->GetStaticMethodID(bridge, "closeNotification", "(Landroid/view/ViewGroup;J)V");
            if (method)
                env->CallStaticVoidMethod(bridge, method, host_resource->view_group,
                                          static_cast<jlong>(request));
            env->DeleteLocalRef(bridge);
            clear_java_exception(env, "Android notification close failed");
        }
    }
    emit_text(NK_EVENT_NOTIFICATION_DISMISSED, NK_INVALID_HANDLE, nullptr, NK_OK, request);
    return NK_OK;
}

nk_result NK_CALL nk_key_get_state(nk_handle handle, nk_key key, nk_input_action *out_action) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    auto resource = surface(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    if (!out_action || key > NK_KEY_LAST)
        return NK_ERROR_INVALID_ARGUMENT;
    *out_action = resource->keys[key];
    return NK_OK;
}

nk_result NK_CALL nk_pointer_button_get_state(nk_handle handle, nk_pointer_button button,
                                              nk_input_action *out_action) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    auto resource = surface(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    if (!out_action || button > NK_POINTER_BUTTON_LAST)
        return NK_ERROR_INVALID_ARGUMENT;
    *out_action = resource->pointer_buttons[button];
    return NK_OK;
}

nk_result NK_CALL nk_pointer_get_position(nk_handle handle, double *out_x, double *out_y) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    auto resource = surface(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    if (!out_x || !out_y)
        return NK_ERROR_INVALID_ARGUMENT;
    *out_x = resource->pointer_x;
    *out_y = resource->pointer_y;
    return NK_OK;
}

nk_result NK_CALL nk_surface_set_text_input_state(nk_handle handle,
                                                  const nk_text_input_state *state) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    auto resource = surface(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    if (!state || state->struct_size < sizeof(nk_text_input_state)) {
        nk::core::set_error("text input state is missing or too small");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    const char *text = state->text ? state->text : "";
    uint32_t codepoints = 0;
    for (const auto *cursor = reinterpret_cast<const unsigned char *>(text); *cursor; ++cursor)
        codepoints += (*cursor & 0xc0u) != 0x80u;
    const uint64_t text_end = static_cast<uint64_t>(state->text_start) + codepoints;
    const bool no_composition = state->composition_start == NK_TEXT_POSITION_NONE &&
                                state->composition_end == NK_TEXT_POSITION_NONE;
    const bool valid_composition = state->composition_start != NK_TEXT_POSITION_NONE &&
                                   state->composition_end != NK_TEXT_POSITION_NONE &&
                                   state->composition_start <= state->composition_end &&
                                   state->composition_start >= state->text_start &&
                                   state->composition_end <= text_end;
    const bool valid_cursor = std::isfinite(state->cursor_x) && std::isfinite(state->cursor_y) &&
                              std::isfinite(state->cursor_width) &&
                              std::isfinite(state->cursor_height) && state->cursor_width >= 0.f &&
                              state->cursor_height >= 0.f;
    if (state->text_start > INT_MAX || state->document_length > INT_MAX ||
        text_end > state->document_length || state->selection_start > state->selection_end ||
        state->selection_start < state->text_start || state->selection_end > text_end ||
        (!no_composition && !valid_composition) || state->input_type > NK_TEXT_INPUT_PASSWORD ||
        (state->flags & ~(NK_TEXT_INPUT_MULTILINE | NK_TEXT_INPUT_AUTOCORRECT |
                          NK_TEXT_INPUT_CAPITALIZE_SENTENCES)) != 0 ||
        state->action > NK_TEXT_INPUT_ACTION_NONE || !valid_cursor) {
        nk::core::set_error("text input ranges are inconsistent with the supplied text");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    auto *env = environment();
    auto java_text = env ? from_utf8(env, text) : nullptr;
    if (!env || !java_text)
        return NK_ERROR_OUT_OF_MEMORY;
    jvalue arguments[15]{};
    arguments[0].l = resource->view;
    arguments[1].l = java_text;
    arguments[2].i = static_cast<jint>(state->text_start);
    arguments[3].i = static_cast<jint>(state->document_length);
    arguments[4].i = static_cast<jint>(state->selection_start);
    arguments[5].i = static_cast<jint>(state->selection_end);
    arguments[6].i = state->composition_start == NK_TEXT_POSITION_NONE
                         ? -1
                         : static_cast<jint>(state->composition_start);
    arguments[7].i = state->composition_end == NK_TEXT_POSITION_NONE
                         ? -1
                         : static_cast<jint>(state->composition_end);
    arguments[8].i = static_cast<jint>(state->input_type);
    arguments[9].i = static_cast<jint>(state->flags);
    arguments[10].i = static_cast<jint>(state->action);
    arguments[11].f = state->cursor_x;
    arguments[12].f = state->cursor_y;
    arguments[13].f = state->cursor_width;
    arguments[14].f = state->cursor_height;
    const auto result = java_void_surface(
        resource, "setSurfaceTextInputState",
        "(Landroid/view/SurfaceView;Ljava/lang/String;IIIIIIIIIFFFF)V", arguments);
    env->DeleteLocalRef(java_text);
    if (result == NK_OK) {
        resource->text_input_state = *state;
        resource->text_input_state.text = nullptr;
        resource->text_input_state_set = true;
        resource->text_input_selection_rects.clear();
        resource->text_input_composition_rects.clear();
        resource->text_input_selection_range_rects.clear();
        resource->text_input_composition_range_rects.clear();
    }
    return result;
}

nk_result NK_CALL nk_surface_set_text_input_geometry(
    nk_handle handle, nk_text_position selection_start, nk_text_position selection_end,
    nk_text_position composition_start, nk_text_position composition_end,
    const uint8_t *selection_rects, uint32_t selection_rect_bytes, const uint8_t *composition_rects,
    uint32_t composition_rect_bytes) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    auto resource = surface(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    if (!resource->text_input_state_set)
        return NK_ERROR_INVALID_ARGUMENT;
    nk::core::TextInputGeometry geometry;
    const auto decode_result = nk::core::result_boundary(
        "unexpected error while decoding Android text input geometry", [&]() -> nk_result {
            if (!nk::core::decode_text_input_geometry(
                    selection_start, selection_end, composition_start, composition_end,
                    selection_rects, selection_rect_bytes, composition_rects,
                    composition_rect_bytes, &geometry) ||
                !nk::core::text_input_geometry_matches_state(geometry,
                                                             resource->text_input_state)) {
                nk::core::set_error("text input geometry ranges do not match the current state");
                return NK_ERROR_INVALID_ARGUMENT;
            }
            return NK_OK;
        });
    if (decode_result != NK_OK)
        return decode_result;
    auto *env = environment();
    if (!env)
        return NK_ERROR_UNKNOWN;
    const auto make_rects = [&](const std::vector<nk_text_input_rect> &rectangles) -> jfloatArray {
        if (rectangles.size() > static_cast<std::size_t>(INT_MAX / 4))
            return nullptr;
        auto result = env->NewFloatArray(static_cast<jsize>(rectangles.size() * 4));
        if (!result)
            return nullptr;
        std::vector<jfloat> values;
#if !NK_ENABLE_NO_EXCEPTIONS
        try {
#endif
            values.reserve(rectangles.size() * 4);
            for (const auto &rect : rectangles) {
                values.push_back(rect.x);
                values.push_back(rect.y);
                values.push_back(rect.width);
                values.push_back(rect.height);
            }
#if !NK_ENABLE_NO_EXCEPTIONS
        } catch (...) {
            env->DeleteLocalRef(result);
            return nullptr;
        }
#endif
        if (!values.empty())
            env->SetFloatArrayRegion(result, 0, static_cast<jsize>(values.size()), values.data());
        return result;
    };
    auto selection = make_rects(geometry.selection_rects);
    auto composition = make_rects(geometry.composition_rects);
    if (!selection || !composition) {
        if (selection)
            env->DeleteLocalRef(selection);
        if (composition)
            env->DeleteLocalRef(composition);
        nk::core::set_error("could not allocate Android text input geometry");
        return NK_ERROR_OUT_OF_MEMORY;
    }
    jvalue arguments[7]{};
    arguments[0].l = resource->view;
    arguments[1].i = static_cast<jint>(selection_start);
    arguments[2].i = static_cast<jint>(selection_end);
    arguments[3].i =
        composition_start == NK_TEXT_POSITION_NONE ? -1 : static_cast<jint>(composition_start);
    arguments[4].i =
        composition_end == NK_TEXT_POSITION_NONE ? -1 : static_cast<jint>(composition_end);
    arguments[5].l = selection;
    arguments[6].l = composition;
    const auto result = java_void_surface(resource, "setSurfaceTextInputGeometry",
                                          "(Landroid/view/SurfaceView;IIII[F[F)V", arguments);
    env->DeleteLocalRef(selection);
    env->DeleteLocalRef(composition);
    if (result == NK_OK) {
        resource->text_input_selection_rects = std::move(geometry.selection_rects);
        resource->text_input_composition_rects = std::move(geometry.composition_rects);
        resource->text_input_selection_range_rects = std::move(geometry.selection_range_rects);
        resource->text_input_composition_range_rects = std::move(geometry.composition_range_rects);
    }
    return result;
}

nk_result NK_CALL nk_surface_set_text_input_active(nk_handle handle, uint32_t active) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    if (active > 1) {
        nk::core::set_error("text input active state must be zero or one");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    auto resource = surface(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    jvalue arguments[2]{};
    arguments[0].l = resource->view;
    arguments[1].z = active ? JNI_TRUE : JNI_FALSE;
    return java_void_surface(resource, "setSurfaceTextInputActive",
                             "(Landroid/view/SurfaceView;Z)V", arguments);
}

nk_result NK_CALL nk_surface_accessibility_set_node(nk_handle handle,
                                                    const nk_accessibility_node *node) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    auto resource = surface(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    uint32_t value_codepoints = 0;
    if (node && node->value)
        for (const auto *cursor = reinterpret_cast<const unsigned char *>(node->value); *cursor;
             ++cursor)
            value_codepoints += (*cursor & 0xc0u) != 0x80u;
    const uint64_t text_end = node ? static_cast<uint64_t>(node->text_start) + value_codepoints : 0;
    const bool no_selection = node &&
                              node->selection_start == NK_ACCESSIBILITY_TEXT_POSITION_NONE &&
                              node->selection_end == NK_ACCESSIBILITY_TEXT_POSITION_NONE;
    const bool valid_selection =
        node && node->selection_start != NK_ACCESSIBILITY_TEXT_POSITION_NONE &&
        node->selection_end != NK_ACCESSIBILITY_TEXT_POSITION_NONE &&
        node->selection_start <= node->selection_end && node->selection_start >= node->text_start &&
        node->selection_end <= text_end;
    if (!node || node->struct_size < sizeof(*node) || node->id == NK_ACCESSIBILITY_ROOT ||
        (node->flags & ~nk::core::accessibility_node_flags) || node->id > INT_MAX ||
        node->parent_id > INT_MAX || node->id == node->parent_id || node->child_index > INT_MAX ||
        node->role > NK_ACCESSIBILITY_ALERT ||
        node->orientation > NK_ACCESSIBILITY_ORIENTATION_VERTICAL ||
        (node->states & ~nk::core::accessibility_states) ||
        (node->actions & ~nk::core::accessibility_actions) || !std::isfinite(node->x) ||
        !std::isfinite(node->y) || !std::isfinite(node->width) || !std::isfinite(node->height) ||
        node->width < 0.f || node->height < 0.f || !nk::core::accessibility_clip_valid(*node) ||
        !std::isfinite(node->numeric_value) || !std::isfinite(node->numeric_minimum) ||
        !std::isfinite(node->numeric_maximum) ||
        (node->role == NK_ACCESSIBILITY_SLIDER && (node->numeric_minimum > node->numeric_maximum ||
                                                   node->numeric_value < node->numeric_minimum ||
                                                   node->numeric_value > node->numeric_maximum))) {
        nk::core::set_error("invalid accessibility node");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    if (text_end > node->document_length || (!no_selection && !valid_selection)) {
        nk::core::set_error("accessibility text ranges are inconsistent with the node value");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    const AndroidSemanticTree::Check check(resource->semantic_tree);
    if (node->parent_id != NK_ACCESSIBILITY_ROOT && !check.exists(node->parent_id)) {
        nk::core::set_error("accessibility node parent does not exist");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    if (!check.may_attach(node->id, node->parent_id)) {
        nk::core::set_error("accessibility node would create a cycle");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    auto *env = environment();
    if (!env)
        return NK_ERROR_UNKNOWN;
    auto label = from_utf8(env, node->label ? node->label : "");
    auto value = from_utf8(env, node->value ? node->value : "");
    if (!label || !value) {
        if (label)
            env->DeleteLocalRef(label);
        if (value)
            env->DeleteLocalRef(value);
        return NK_ERROR_OUT_OF_MEMORY;
    }
    jvalue arguments[25]{};
    arguments[0].l = resource->view;
    arguments[1].i = static_cast<jint>(node->id);
    arguments[2].i = static_cast<jint>(node->parent_id);
    arguments[3].i = static_cast<jint>(node->child_index);
    arguments[4].i = static_cast<jint>(node->role);
    arguments[5].i = static_cast<jint>(node->states);
    arguments[6].i = static_cast<jint>(node->actions);
    arguments[7].i = static_cast<jint>(node->flags);
    arguments[8].f = node->x;
    arguments[9].f = node->y;
    arguments[10].f = node->width;
    arguments[11].f = node->height;
    arguments[12].f = node->clip_x;
    arguments[13].f = node->clip_y;
    arguments[14].f = node->clip_width;
    arguments[15].f = node->clip_height;
    arguments[16].l = label;
    arguments[17].l = value;
    arguments[18].d = node->numeric_value;
    arguments[19].d = node->numeric_minimum;
    arguments[20].d = node->numeric_maximum;
    arguments[21].i = static_cast<jint>(node->text_start);
    arguments[22].i = static_cast<jint>(node->document_length);
    arguments[23].i = node->selection_start == NK_ACCESSIBILITY_TEXT_POSITION_NONE
                          ? -1
                          : static_cast<jint>(node->selection_start);
    arguments[24].i = node->selection_end == NK_ACCESSIBILITY_TEXT_POSITION_NONE
                          ? -1
                          : static_cast<jint>(node->selection_end);
    const auto result = java_void_surface(
        resource, "setSurfaceAccessibilityNode",
        "(Landroid/view/SurfaceView;IIIIIIIFFFFFFFFLjava/lang/String;Ljava/lang/String;DDDIIII)V",
        arguments);
    env->DeleteLocalRef(label);
    env->DeleteLocalRef(value);
    if (result == NK_OK) {
        std::vector<AndroidSemanticNode> set_nodes{{node->id, node->parent_id, node->child_index}};
        resource->semantic_tree.apply({}, set_nodes);
    }
    return result;
}

nk_result NK_CALL nk_surface_accessibility_remove_node(nk_handle handle,
                                                       nk_accessibility_node_id node) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    auto resource = surface(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    if (!node || node > INT_MAX)
        return NK_ERROR_INVALID_ARGUMENT;
    AndroidSemanticTree::Check check(resource->semantic_tree);
    if (!check.remove(node))
        return NK_ERROR_INVALID_ARGUMENT;
    jvalue arguments[2]{};
    arguments[0].l = resource->view;
    arguments[1].i = static_cast<jint>(node);
    const auto result = java_void_surface(resource, "removeSurfaceAccessibilityNode",
                                          "(Landroid/view/SurfaceView;I)V", arguments);
    if (result == NK_OK) {
        std::vector<AndroidSemanticNode> none;
        resource->semantic_tree.apply(check.removed(), none);
    }
    return result;
}

nk_result NK_CALL nk_surface_accessibility_clear(nk_handle handle) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    auto resource = surface(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    jvalue arguments[1]{};
    arguments[0].l = resource->view;
    const auto result = java_void_surface(resource, "clearSurfaceAccessibility",
                                          "(Landroid/view/SurfaceView;)V", arguments);
    if (result == NK_OK)
        resource->semantic_tree.clear();
    return result;
}

nk_result NK_CALL nk_surface_accessibility_set_focus(nk_handle handle,
                                                     nk_accessibility_node_id node) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    auto resource = surface(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    if (node > INT_MAX)
        return NK_ERROR_INVALID_ARGUMENT;
    if (node != NK_ACCESSIBILITY_ROOT && !resource->semantic_tree.nodes.count(node))
        return NK_ERROR_INVALID_ARGUMENT;
    jvalue arguments[2]{};
    arguments[0].l = resource->view;
    arguments[1].i = static_cast<jint>(node);
    return java_void_surface(resource, "setSurfaceAccessibilityFocus",
                             "(Landroid/view/SurfaceView;I)V", arguments);
}

nk_result NK_CALL nk_surface_accessibility_update(nk_handle handle,
                                                  const nk_accessibility_update *update) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    auto resource = surface(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    if (!update || update->struct_size < sizeof(*update) ||
        (update->flags & ~NK_ACCESSIBILITY_UPDATE_FOCUS) ||
        (update->node_count && !update->nodes) ||
        (update->removed_node_count && !update->removed_nodes) ||
        update->node_count > INT_MAX / 10 || update->removed_node_count > INT_MAX ||
        update->focus > INT_MAX) {
        nk::core::set_error("invalid accessibility update");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    // Checked in full before Java sees it, so an invalid update leaves the tree as it was.
    AndroidSemanticTree::Check check(resource->semantic_tree);
    for (uint32_t index = 0; index < update->removed_node_count; ++index)
        if (!check.remove(update->removed_nodes[index])) {
            nk::core::set_error("accessibility update removes an unknown node");
            return NK_ERROR_INVALID_ARGUMENT;
        }
    std::vector<AndroidSemanticNode> set_nodes;
    set_nodes.reserve(update->node_count);
    for (uint32_t index = 0; index < update->node_count; ++index) {
        const auto &node = update->nodes[index];
        uint32_t value_codepoints = 0;
        if (node.value)
            for (const auto *cursor = reinterpret_cast<const unsigned char *>(node.value); *cursor;
                 ++cursor)
                value_codepoints += (*cursor & 0xc0u) != 0x80u;
        const uint64_t text_end = static_cast<uint64_t>(node.text_start) + value_codepoints;
        const bool no_selection = node.selection_start == NK_ACCESSIBILITY_TEXT_POSITION_NONE &&
                                  node.selection_end == NK_ACCESSIBILITY_TEXT_POSITION_NONE;
        const bool valid_selection = node.selection_start != NK_ACCESSIBILITY_TEXT_POSITION_NONE &&
                                     node.selection_end != NK_ACCESSIBILITY_TEXT_POSITION_NONE &&
                                     node.selection_start <= node.selection_end &&
                                     node.selection_start >= node.text_start &&
                                     node.selection_end <= text_end;
        if (node.struct_size < sizeof(node) || !node.id || node.id > INT_MAX ||
            (node.flags & ~nk::core::accessibility_node_flags) || node.parent_id > INT_MAX ||
            node.id == node.parent_id || node.child_index > INT_MAX ||
            node.role > NK_ACCESSIBILITY_ALERT ||
            node.orientation > NK_ACCESSIBILITY_ORIENTATION_VERTICAL ||
            (node.states & ~nk::core::accessibility_states) ||
            (node.actions & ~nk::core::accessibility_actions) || node.text_start > INT_MAX ||
            node.document_length > INT_MAX || text_end > node.document_length ||
            (!no_selection && !valid_selection) || !std::isfinite(node.x) ||
            !std::isfinite(node.y) || !std::isfinite(node.width) || !std::isfinite(node.height) ||
            node.width < 0 || node.height < 0 || !nk::core::accessibility_clip_valid(node) ||
            !std::isfinite(node.numeric_value) || !std::isfinite(node.numeric_minimum) ||
            !std::isfinite(node.numeric_maximum) ||
            (node.role == NK_ACCESSIBILITY_SLIDER && (node.numeric_minimum > node.numeric_maximum ||
                                                      node.numeric_value < node.numeric_minimum ||
                                                      node.numeric_value > node.numeric_maximum)) ||
            (node.parent_id && !check.exists(node.parent_id))) {
            nk::core::set_error("invalid node in accessibility update");
            return NK_ERROR_INVALID_ARGUMENT;
        }
        if (!check.may_attach(node.id, node.parent_id)) {
            nk::core::set_error("accessibility update would create a cycle");
            return NK_ERROR_INVALID_ARGUMENT;
        }
        check.set(node.id, node.parent_id);
        set_nodes.push_back({node.id, node.parent_id, node.child_index});
    }
    if ((update->flags & NK_ACCESSIBILITY_UPDATE_FOCUS) && update->focus &&
        !check.exists(update->focus)) {
        nk::core::set_error("accessibility update focuses an unknown node");
        return NK_ERROR_INVALID_ARGUMENT;
    }

    auto *env = environment();
    if (!env)
        return NK_ERROR_WRONG_THREAD;
    const auto node_count = static_cast<jsize>(update->node_count);
    auto integers = env->NewIntArray(node_count * 11);
    auto bounds = env->NewFloatArray(node_count * 8);
    auto ranges = env->NewDoubleArray(node_count * 3);
    auto removed = env->NewIntArray(static_cast<jsize>(update->removed_node_count));
    auto string_class = env->FindClass("java/lang/String");
    auto labels = string_class ? env->NewObjectArray(node_count, string_class, nullptr) : nullptr;
    auto values = string_class ? env->NewObjectArray(node_count, string_class, nullptr) : nullptr;
    if (!integers || !bounds || !ranges || !removed || !string_class || !labels || !values) {
        clear_java_exception(env, "Android accessibility update allocation failed");
        return NK_ERROR_OUT_OF_MEMORY;
    }
    std::vector<jint> integer_values(update->node_count * 11);
    std::vector<jfloat> bound_values(update->node_count * 8);
    std::vector<jdouble> range_values(update->node_count * 3);
    std::vector<jint> removed_values(update->removed_node_count);
    for (uint32_t index = 0; index < update->node_count; ++index) {
        const auto &node = update->nodes[index];
        const auto integer = index * 11;
        integer_values[integer] = static_cast<jint>(node.id);
        integer_values[integer + 1] = static_cast<jint>(node.parent_id);
        integer_values[integer + 2] = static_cast<jint>(node.child_index);
        integer_values[integer + 3] = static_cast<jint>(node.role);
        integer_values[integer + 4] = static_cast<jint>(node.states);
        integer_values[integer + 5] = static_cast<jint>(node.actions);
        integer_values[integer + 6] = static_cast<jint>(node.text_start);
        integer_values[integer + 7] = static_cast<jint>(node.document_length);
        integer_values[integer + 8] = node.selection_start == NK_ACCESSIBILITY_TEXT_POSITION_NONE
                                          ? -1
                                          : static_cast<jint>(node.selection_start);
        integer_values[integer + 9] = node.selection_end == NK_ACCESSIBILITY_TEXT_POSITION_NONE
                                          ? -1
                                          : static_cast<jint>(node.selection_end);
        integer_values[integer + 10] = static_cast<jint>(node.flags);
        const auto rectangle = index * 8;
        bound_values[rectangle] = node.x;
        bound_values[rectangle + 1] = node.y;
        bound_values[rectangle + 2] = node.width;
        bound_values[rectangle + 3] = node.height;
        bound_values[rectangle + 4] = node.clip_x;
        bound_values[rectangle + 5] = node.clip_y;
        bound_values[rectangle + 6] = node.clip_width;
        bound_values[rectangle + 7] = node.clip_height;
        const auto range = index * 3;
        range_values[range] = node.numeric_value;
        range_values[range + 1] = node.numeric_minimum;
        range_values[range + 2] = node.numeric_maximum;
        auto label = from_utf8(env, node.label ? node.label : "");
        auto value = from_utf8(env, node.value ? node.value : "");
        if (!label || !value) {
            clear_java_exception(env, "Android accessibility string allocation failed");
            return NK_ERROR_OUT_OF_MEMORY;
        }
        env->SetObjectArrayElement(labels, static_cast<jsize>(index), label);
        env->SetObjectArrayElement(values, static_cast<jsize>(index), value);
        env->DeleteLocalRef(label);
        env->DeleteLocalRef(value);
    }
    for (uint32_t index = 0; index < update->removed_node_count; ++index)
        removed_values[index] = static_cast<jint>(update->removed_nodes[index]);
    env->SetIntArrayRegion(integers, 0, node_count * 11, integer_values.data());
    env->SetFloatArrayRegion(bounds, 0, node_count * 8, bound_values.data());
    env->SetDoubleArrayRegion(ranges, 0, node_count * 3, range_values.data());
    if (!removed_values.empty())
        env->SetIntArrayRegion(removed, 0, static_cast<jsize>(removed_values.size()),
                               removed_values.data());
    jvalue arguments[9]{};
    arguments[0].l = resource->view;
    arguments[1].l = integers;
    arguments[2].l = bounds;
    arguments[3].l = labels;
    arguments[4].l = values;
    arguments[5].l = ranges;
    arguments[6].l = removed;
    arguments[7].i = static_cast<jint>(update->focus);
    arguments[8].z = (update->flags & NK_ACCESSIBILITY_UPDATE_FOCUS) ? JNI_TRUE : JNI_FALSE;
    const auto result = java_void_surface(
        resource, "updateSurfaceAccessibility",
        "(Landroid/view/SurfaceView;[I[F[Ljava/lang/String;[Ljava/lang/String;[D[IIZ)V", arguments);
    env->DeleteLocalRef(integers);
    env->DeleteLocalRef(bounds);
    env->DeleteLocalRef(labels);
    env->DeleteLocalRef(values);
    env->DeleteLocalRef(ranges);
    env->DeleteLocalRef(removed);
    env->DeleteLocalRef(string_class);
    if (result == NK_OK)
        resource->semantic_tree.apply(check.removed(), set_nodes);
    return result;
}

nk_result NK_CALL nk_surface_accessibility_set_text_ranges(
    nk_handle handle, nk_accessibility_node_id node, const nk_accessibility_text_range *ranges,
    uint32_t range_count) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    auto resource = surface(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    if (!node || node > INT_MAX || !resource->semantic_tree.nodes.count(node) ||
        (range_count && !ranges) || range_count > INT_MAX / 4) {
        nk::core::set_error("invalid accessibility text ranges");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    std::vector<jint> positions(range_count * 2);
    std::vector<jfloat> bounds(range_count * 4);
    nk_accessibility_text_position previous = 0;
    for (uint32_t index = 0; index < range_count; ++index) {
        const auto &range = ranges[index];
        if (range.start >= range.end || range.start < previous || range.end > INT_MAX ||
            !std::isfinite(range.x) || !std::isfinite(range.y) || !std::isfinite(range.width) ||
            !std::isfinite(range.height) || range.width < 0 || range.height < 0) {
            nk::core::set_error("accessibility text ranges are invalid or unordered");
            return NK_ERROR_INVALID_ARGUMENT;
        }
        positions[index * 2] = static_cast<jint>(range.start);
        positions[index * 2 + 1] = static_cast<jint>(range.end);
        bounds[index * 4] = range.x;
        bounds[index * 4 + 1] = range.y;
        bounds[index * 4 + 2] = range.width;
        bounds[index * 4 + 3] = range.height;
        previous = range.end;
    }
    auto *env = environment();
    if (!env)
        return NK_ERROR_WRONG_THREAD;
    auto java_positions = env->NewIntArray(static_cast<jsize>(positions.size()));
    auto java_bounds = env->NewFloatArray(static_cast<jsize>(bounds.size()));
    if (!java_positions || !java_bounds) {
        clear_java_exception(env, "Android accessibility range allocation failed");
        return NK_ERROR_OUT_OF_MEMORY;
    }
    if (!positions.empty())
        env->SetIntArrayRegion(java_positions, 0, static_cast<jsize>(positions.size()),
                               positions.data());
    if (!bounds.empty())
        env->SetFloatArrayRegion(java_bounds, 0, static_cast<jsize>(bounds.size()), bounds.data());
    jvalue arguments[4]{};
    arguments[0].l = resource->view;
    arguments[1].i = static_cast<jint>(node);
    arguments[2].l = java_positions;
    arguments[3].l = java_bounds;
    const auto result = java_void_surface(resource, "setSurfaceAccessibilityTextRanges",
                                          "(Landroid/view/SurfaceView;I[I[F)V", arguments);
    env->DeleteLocalRef(java_positions);
    env->DeleteLocalRef(java_bounds);
    return result;
}

nk_result NK_CALL nk_joystick_list(nk_handle *output, uint32_t *inout_count) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    if (!inout_count)
        return NK_ERROR_INVALID_ARGUMENT;
    const auto required = static_cast<uint32_t>(joysticks.size());
    if (!output || *inout_count < required) {
        *inout_count = required;
        return required ? NK_ERROR_BUFFER_TOO_SMALL : NK_OK;
    }
    uint32_t index = 0;
    for (const auto &[device, resource] : joysticks)
        output[index++] = resource->handle;
    *inout_count = required;
    return NK_OK;
}

nk_result NK_CALL nk_joystick_get_name(nk_handle handle, char *buffer, uint32_t *inout_size) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    auto resource = joystick(handle);
    return resource ? copy_string_result(resource->name, buffer, inout_size)
                    : NK_ERROR_INVALID_HANDLE;
}

nk_result NK_CALL nk_joystick_get_guid(nk_handle handle, char *buffer, uint32_t *inout_size) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    auto resource = joystick(handle);
    return resource ? copy_string_result(resource->guid, buffer, inout_size)
                    : NK_ERROR_INVALID_HANDLE;
}

nk_result NK_CALL nk_joystick_get_axes(nk_handle handle, float *axes, uint32_t *inout_count) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    auto resource = joystick(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    if (!inout_count)
        return NK_ERROR_INVALID_ARGUMENT;
    if (!axes || *inout_count < resource->axes.size()) {
        *inout_count = resource->axes.size();
        return NK_ERROR_BUFFER_TOO_SMALL;
    }
    std::copy(resource->axes.begin(), resource->axes.end(), axes);
    *inout_count = resource->axes.size();
    return NK_OK;
}

nk_result NK_CALL nk_joystick_get_buttons(nk_handle handle, uint8_t *buttons,
                                          uint32_t *inout_count) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    auto resource = joystick(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    if (!inout_count)
        return NK_ERROR_INVALID_ARGUMENT;
    if (!buttons || *inout_count < resource->buttons.size()) {
        *inout_count = resource->buttons.size();
        return NK_ERROR_BUFFER_TOO_SMALL;
    }
    std::copy(resource->buttons.begin(), resource->buttons.end(), buttons);
    *inout_count = resource->buttons.size();
    return NK_OK;
}

nk_result NK_CALL nk_joystick_get_hats(nk_handle handle, uint8_t *hats, uint32_t *inout_count) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    if (!joystick(handle))
        return NK_ERROR_INVALID_HANDLE;
    if (!inout_count)
        return NK_ERROR_INVALID_ARGUMENT;
    *inout_count = 0;
    (void)hats;
    return NK_OK;
}

nk_result NK_CALL nk_joystick_get_diagnostics(char *buffer, uint32_t *inout_size) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    return copy_string_result({}, buffer, inout_size);
}

nk_result NK_CALL nk_surface_create(nk_handle parent, const nk_surface_options *options,
                                    nk_handle *out_surface) {
    return nk::core::result_boundary(
        "unexpected error while creating an Android graphics surface", [&]() -> nk_result {
            if (const auto thread = require_thread(); thread != NK_OK)
                return thread;
            auto parent_resource = host(parent);
            if (!parent_resource) {
                nk::core::set_error("Android graphics surface parent is not a mobile host");
                return NK_ERROR_INVALID_HANDLE;
            }
            if (!options || options->struct_size < sizeof(*options) || !out_surface ||
                options->width <= 0 || options->height <= 0 ||
                (options->api != NK_GRAPHICS_OPENGL_ES && options->api != NK_GRAPHICS_VULKAN)) {
                nk::core::set_error("invalid Android graphics surface options");
                return NK_ERROR_INVALID_ARGUMENT;
            }
            *out_surface = NK_INVALID_HANDLE;
            const bool vulkan = options->api == NK_GRAPHICS_VULKAN;
            const uint32_t major =
                vulkan ? 0 : (options->major_version ? options->major_version : 2);
            if ((!vulkan && major != 2 && major != 3) || options->minor_version != 0 ||
                (options->flags & (NK_SURFACE_DEBUG_CONTEXT | NK_SURFACE_FORWARD_COMPATIBLE))) {
                nk::core::set_error("unsupported Android graphics surface configuration");
                return NK_ERROR_UNSUPPORTED;
            }
            if (vulkan && (options->major_version || options->share_surface ||
                           (options->flags & (NK_SURFACE_DEPTH | NK_SURFACE_STENCIL)))) {
                nk::core::set_error("Vulkan surfaces do not accept GL context options");
                return NK_ERROR_INVALID_ARGUMENT;
            }
            auto shared = options->share_surface ? surface(options->share_surface) : nullptr;
            if (options->share_surface && !shared) {
                nk::core::set_error("invalid shared Android graphics surface");
                return NK_ERROR_INVALID_HANDLE;
            }
            if (shared && (shared->host != parent || shared->api != options->api ||
                           shared->major_version != major)) {
                nk::core::set_error("shared surfaces must use identical context options");
                return NK_ERROR_INVALID_ARGUMENT;
            }
            if (!vulkan && egl_display == EGL_NO_DISPLAY) {
                egl_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
                if (egl_display == EGL_NO_DISPLAY ||
                    !eglInitialize(egl_display, nullptr, nullptr)) {
                    egl_display = EGL_NO_DISPLAY;
                    nk::core::set_error("Android EGL display initialization failed");
                    return NK_ERROR_UNSUPPORTED;
                }
            }
            EGLConfig config = nullptr;
            EGLContext context = EGL_NO_CONTEXT;
            if (!vulkan) {
                EGLint attributes[] = {EGL_SURFACE_TYPE,
                                       EGL_WINDOW_BIT,
                                       EGL_RENDERABLE_TYPE,
                                       major == 3 ? 0x0040 : EGL_OPENGL_ES2_BIT,
                                       EGL_RED_SIZE,
                                       8,
                                       EGL_GREEN_SIZE,
                                       8,
                                       EGL_BLUE_SIZE,
                                       8,
                                       EGL_ALPHA_SIZE,
                                       (options->flags & NK_SURFACE_ALPHA) ? 8 : 0,
                                       EGL_DEPTH_SIZE,
                                       (options->flags & NK_SURFACE_DEPTH) ? 16 : 0,
                                       EGL_STENCIL_SIZE,
                                       (options->flags & NK_SURFACE_STENCIL) ? 8 : 0,
                                       EGL_NONE};
                EGLint config_count = 0;
                if (!eglChooseConfig(egl_display, attributes, &config, 1, &config_count) ||
                    config_count == 0) {
                    nk::core::set_error("Android EGL configuration is unavailable");
                    return NK_ERROR_UNSUPPORTED;
                }
                EGLint context_attributes[] = {EGL_CONTEXT_CLIENT_VERSION,
                                               static_cast<EGLint>(major), EGL_NONE};
                eglBindAPI(EGL_OPENGL_ES_API);
                context =
                    eglCreateContext(egl_display, config, shared ? shared->context : EGL_NO_CONTEXT,
                                     context_attributes);
                if (context == EGL_NO_CONTEXT) {
                    nk::core::set_error("Android OpenGL ES context creation failed");
                    return NK_ERROR_UNSUPPORTED;
                }
            }
            auto resource = std::make_shared<AndroidSurface>();
            resource->host = parent;
            resource->display = egl_display;
            resource->config = config;
            resource->context = context;
            resource->api = options->api;
            resource->major_version = major;
            resource->minor_version = options->minor_version;
            resource->context_flags =
                options->flags & (NK_SURFACE_DEBUG_CONTEXT | NK_SURFACE_FORWARD_COMPATIBLE);
            resource->shared_surface = shared;
            const auto handle =
                nk::core::handles().insert(nk::core::ResourceType::surface, resource);
            if (!handle) {
                if (context != EGL_NO_CONTEXT)
                    eglDestroyContext(egl_display, context);
                return NK_ERROR_OUT_OF_MEMORY;
            }
            resource->handle = handle;
            surfaces.emplace(handle, resource);
            if (shared)
                ++shared->share_dependents;
            auto *env = environment();
            auto *bridge = env ? bridge_class(env) : nullptr;
            auto method = bridge ? env->GetStaticMethodID(
                                       bridge, "createSurface",
                                       "(Landroid/view/ViewGroup;JIIIII)Landroid/view/SurfaceView;")
                                 : nullptr;
            jobject view =
                method ? env->CallStaticObjectMethod(
                             bridge, method, parent_resource->view_group,
                             static_cast<jlong>(handle), static_cast<jint>(options->flags),
                             static_cast<jint>(options->x), static_cast<jint>(options->y),
                             static_cast<jint>(options->width), static_cast<jint>(options->height))
                       : nullptr;
            if (bridge)
                env->DeleteLocalRef(bridge);
            if (!method || clear_java_exception(env, "Android SurfaceView creation failed") ||
                !view) {
                destroy_surface(handle);
                return NK_ERROR_UNKNOWN;
            }
            resource->view = env->NewGlobalRef(view);
            if (!resource->view) {
                jvalue arguments[1]{};
                arguments[0].l = view;
                java_void_surface(resource, "destroySurface", "(Landroid/view/SurfaceView;)V",
                                  arguments);
                env->DeleteLocalRef(view);
                destroy_surface(handle);
                return NK_ERROR_OUT_OF_MEMORY;
            }
            env->DeleteLocalRef(view);
            *out_surface = handle;
            return NK_OK;
        });
}

nk_result NK_CALL nk_surface_destroy(nk_handle handle) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    return destroy_surface(handle);
}

nk_result NK_CALL nk_surface_show(nk_handle handle, uint32_t visible) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    auto resource = surface(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    jvalue arguments[2]{};
    arguments[0].l = resource->view;
    arguments[1].z = visible ? JNI_TRUE : JNI_FALSE;
    return java_void_surface(resource, "showSurface", "(Landroid/view/SurfaceView;Z)V", arguments);
}

nk_result NK_CALL nk_surface_set_bounds(nk_handle handle, int32_t x, int32_t y, int32_t width,
                                        int32_t height) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    auto resource = surface(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    if (width <= 0 || height <= 0)
        return NK_ERROR_INVALID_ARGUMENT;
    jvalue arguments[5]{};
    arguments[0].l = resource->view;
    arguments[1].i = x;
    arguments[2].i = y;
    arguments[3].i = width;
    arguments[4].i = height;
    return java_void_surface(resource, "setSurfaceBounds", "(Landroid/view/SurfaceView;IIII)V",
                             arguments);
}

nk_result NK_CALL nk_surface_make_current(nk_handle handle) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    auto resource = surface(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    if (resource->api != NK_GRAPHICS_OPENGL_ES) {
        nk::core::set_error("operation requires an Android OpenGL ES surface");
        return NK_ERROR_UNSUPPORTED;
    }
    if (resource->surface_destroy_pending.load(std::memory_order_acquire)) {
        nk::core::set_error("Android graphics surface is being destroyed");
        return NK_ERROR_SURFACE_LOST;
    }
    if (resource->context_lost.load(std::memory_order_acquire) &&
        !recreate_egl_context(*resource)) {
        nk::core::set_error("Android EGL context could not be recreated");
        return NK_ERROR_SURFACE_LOST;
    }
    const EGLSurface egl_surface = resource->surface.load(std::memory_order_acquire);
    if (egl_surface == EGL_NO_SURFACE) {
        nk::core::set_error("Android graphics surface is not ready");
        return NK_ERROR_INVALID_REQUEST;
    }
    if (!eglMakeCurrent(resource->display, egl_surface, egl_surface, resource->context)) {
        const EGLint error = eglGetError();
        if (error == EGL_CONTEXT_LOST) {
            resource->context_lost.store(true, std::memory_order_release);
            (void)recreate_egl_context(*resource);
            nk::core::set_error("Android EGL context was lost");
            return NK_ERROR_SURFACE_LOST;
        }
        if (error == EGL_BAD_SURFACE || error == EGL_BAD_NATIVE_WINDOW) {
            nk::core::set_error("Android EGL surface is no longer available");
            return NK_ERROR_SURFACE_LOST;
        }
        nk::core::set_error("could not make the Android EGL context current");
        return NK_ERROR_UNKNOWN;
    }
    resource->frame_prepared.store(true, std::memory_order_release);
    return NK_OK;
}

nk_result NK_CALL nk_surface_present(nk_handle handle) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    auto resource = surface(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    /* A surface-loss callback may mark an acquired frame pending while the
       legacy callback is still unwinding. Rebind the still-valid EGL target
       directly so the frame can be closed and release_surface_window() can
       complete the deferred destruction. */
    if (!resource->frame_prepared.load(std::memory_order_acquire)) {
        if (const auto result = nk_surface_make_current(handle); result != NK_OK)
            return result;
        resource = surface(handle);
        if (!resource)
            return NK_ERROR_INVALID_HANDLE;
    } else {
        const EGLSurface egl_surface = resource->surface.load(std::memory_order_acquire);
        if (!eglMakeCurrent(resource->display, egl_surface, egl_surface, resource->context)) {
            const EGLint error = eglGetError();
            resource->frame_prepared.store(false, std::memory_order_release);
            apply_pending_resize(*resource);
            if (resource->surface_destroy_pending.load(std::memory_order_acquire))
                release_surface_window(*resource);
            if (error == EGL_CONTEXT_LOST) {
                resource->context_lost.store(true, std::memory_order_release);
                (void)recreate_egl_context(*resource);
                nk::core::set_error("Android EGL context was lost");
                return NK_ERROR_SURFACE_LOST;
            }
            if (error == EGL_BAD_SURFACE || error == EGL_BAD_NATIVE_WINDOW) {
                nk::core::set_error("Android EGL surface is no longer available");
                return NK_ERROR_SURFACE_LOST;
            }
            nk::core::set_error("could not make the Android EGL context current");
            return NK_ERROR_UNKNOWN;
        }
    }
    const EGLSurface swap_surface = resource->surface.load(std::memory_order_acquire);
    if (!eglSwapBuffers(resource->display, swap_surface)) {
        const EGLint error = eglGetError();
        resource->frame_prepared.store(false, std::memory_order_release);
        apply_pending_resize(*resource);
        if (resource->surface_destroy_pending.load(std::memory_order_acquire))
            release_surface_window(*resource);
        if (error == EGL_CONTEXT_LOST) {
            resource->context_lost.store(true, std::memory_order_release);
            (void)recreate_egl_context(*resource);
            nk::core::set_error("Android EGL context was lost");
            return NK_ERROR_SURFACE_LOST;
        }
        if (error == EGL_BAD_SURFACE || error == EGL_BAD_NATIVE_WINDOW) {
            nk::core::set_error("Android EGL surface is no longer available");
            return NK_ERROR_SURFACE_LOST;
        }
        nk::core::set_error("could not present the Android EGL surface");
        return NK_ERROR_UNKNOWN;
    }
    resource->frame_prepared.store(false, std::memory_order_release);
    apply_pending_resize(*resource);
    if (resource->surface_destroy_pending.load(std::memory_order_acquire))
        release_surface_window(*resource);
    return NK_OK;
}

extern "C++" std::shared_ptr<AndroidSurface>
frame_target_surface(const nk_surface_frame_target *target) {
    if (!target)
        return nullptr;
    if (target->frame != NK_INVALID_HANDLE) {
        nk::core::FrameTicket ticket{};
        if (nk::core::lookup_frame_ticket(target->frame, &ticket))
            return surface(ticket.surface);
    }
    if (target->device.id)
        return surface(static_cast<nk_handle>(target->device.id));
    return nullptr;
}

nk_result NK_CALL nk_graphics_bind_frame_target(const nk_surface_frame_target *target) {
    if (!target || target->api != NK_GRAPHICS_OPENGL_ES || !target->native_device ||
        !target->native_context)
        return NK_ERROR_INVALID_ARGUMENT;
    const auto resource = frame_target_surface(target);
    if (resource && (resource->surface_destroy_pending.load(std::memory_order_acquire) ||
                     resource->context_lost.load(std::memory_order_acquire))) {
        nk::core::set_error("Android surface or EGL context was lost before render binding");
        return NK_ERROR_SURFACE_LOST;
    }
    const auto display =
        reinterpret_cast<EGLDisplay>(static_cast<uintptr_t>(target->native_device));
    const auto context =
        reinterpret_cast<EGLContext>(static_cast<uintptr_t>(target->native_context));
    if (target->frame == NK_INVALID_HANDLE && eglGetCurrentContext() == context &&
        eglGetCurrentDisplay() == display)
        return NK_OK;
    EGLSurface surface =
        target->native_present_target
            ? reinterpret_cast<EGLSurface>(static_cast<uintptr_t>(target->native_present_target))
            : EGL_NO_SURFACE;
    if (target->frame == NK_INVALID_HANDLE && resource && resource->context == context)
        surface = resource->surface.load(std::memory_order_acquire);
    if (!eglMakeCurrent(display, surface, surface, context)) {
        const EGLint error = eglGetError();
        if (error == EGL_CONTEXT_LOST) {
            if (resource)
                resource->context_lost.store(true, std::memory_order_release);
            eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            nk::core::set_error("Android EGL context was lost");
            return NK_ERROR_SURFACE_LOST;
        }
        if (error == EGL_BAD_SURFACE || error == EGL_BAD_NATIVE_WINDOW) {
            nk::core::set_error("Android EGL frame drawable is no longer available");
            return NK_ERROR_SURFACE_LOST;
        }
        nk::core::set_error("could not bind the Android EGL frame target");
        return NK_ERROR_UNKNOWN;
    }
    return NK_OK;
}

nk_result NK_CALL nk_graphics_unbind_frame_target(const nk_surface_frame_target *target) {
    if (!target || target->api != NK_GRAPHICS_OPENGL_ES || !target->native_device)
        return NK_ERROR_INVALID_ARGUMENT;
    const auto display =
        reinterpret_cast<EGLDisplay>(static_cast<uintptr_t>(target->native_device));
    if (!eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT)) {
        const EGLint error = eglGetError();
        if (error == EGL_CONTEXT_LOST) {
            if (const auto resource = frame_target_surface(target))
                resource->context_lost.store(true, std::memory_order_release);
            nk::core::set_error("Android EGL context was lost");
            return NK_ERROR_SURFACE_LOST;
        }
        nk::core::set_error("could not release the Android EGL frame target");
        return NK_ERROR_UNKNOWN;
    }
    return NK_OK;
}

nk_result NK_CALL nk_frame_backend_submit(const nk_surface_frame_target *target) {
    if (!target || target->api != NK_GRAPHICS_OPENGL_ES || !target->native_device ||
        !target->native_present_target)
        return NK_ERROR_INVALID_ARGUMENT;
    const auto resource = frame_target_surface(target);
    if (resource && (resource->surface_destroy_pending.load(std::memory_order_acquire) ||
                     resource->context_lost.load(std::memory_order_acquire))) {
        nk::core::set_error("Android surface or EGL context was lost before render submit");
        return NK_ERROR_SURFACE_LOST;
    }
    const auto display =
        reinterpret_cast<EGLDisplay>(static_cast<uintptr_t>(target->native_device));
    const auto surface =
        reinterpret_cast<EGLSurface>(static_cast<uintptr_t>(target->native_present_target));
    if (!eglSwapBuffers(display, surface)) {
        const EGLint error = eglGetError();
        if (error == EGL_CONTEXT_LOST) {
            if (resource)
                resource->context_lost.store(true, std::memory_order_release);
            eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            nk::core::set_error("Android EGL context was lost");
            return NK_ERROR_SURFACE_LOST;
        }
        if (error == EGL_BAD_SURFACE || error == EGL_BAD_NATIVE_WINDOW) {
            nk::core::set_error("Android EGL frame drawable is no longer available");
            return NK_ERROR_SURFACE_LOST;
        }
        nk::core::set_error("could not present the Android EGL surface");
        return NK_ERROR_UNKNOWN;
    }
    /* RENDER keeps the context current until its sealed plan releases any
       retained external images; the scheduler unbinds it at task completion. */
    return NK_OK;
}

nk_result NK_CALL nk_frame_backend_finish(nk_handle handle, const nk_surface_frame_target *) {
    if (const auto result = require_thread(); result != NK_OK)
        return result;
    auto resource = surface(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    if (!resource->frame_prepared.load(std::memory_order_acquire)) {
        if (resource->surface.load(std::memory_order_acquire) == EGL_NO_SURFACE)
            return NK_ERROR_SURFACE_LOST;
        nk::core::set_error("Android surface has no prepared frame");
        return NK_ERROR_INVALID_REQUEST;
    }
    resource->frame_prepared.store(false, std::memory_order_release);
    apply_pending_resize(*resource);
    if (resource->surface_destroy_pending.load(std::memory_order_acquire))
        release_surface_window(*resource);
    else if (resource->context_lost.load(std::memory_order_acquire))
        (void)recreate_egl_context(*resource);
    return NK_OK;
}

nk_result NK_CALL nk_surface_set_frame_callback(nk_handle handle,
                                                nk_surface_frame_callback callback,
                                                void *user_data) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    auto resource = surface(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    if (callback &&
        (resource->api != NK_GRAPHICS_OPENGL_ES || nk::core::render_executor_physical())) {
        nk::core::set_error("Android frame callbacks require an OpenGL ES surface");
        return NK_ERROR_UNSUPPORTED;
    }
    if (!callback) {
        resource->frame_callback = nullptr;
        resource->frame_user_data = nullptr;
        jvalue arguments[2]{};
        arguments[0].l = resource->view;
        arguments[1].z = JNI_FALSE;
        return java_void_surface(resource, "setSurfaceFrameCallback",
                                 "(Landroid/view/SurfaceView;Z)V", arguments);
    }
    resource->frame_callback = callback;
    resource->frame_user_data = user_data;
    jvalue arguments[2]{};
    arguments[0].l = resource->view;
    arguments[1].z = JNI_TRUE;
    const auto result = java_void_surface(resource, "setSurfaceFrameCallback",
                                          "(Landroid/view/SurfaceView;Z)V", arguments);
    if (result != NK_OK) {
        resource->frame_callback = nullptr;
        resource->frame_user_data = nullptr;
    }
    return result;
}

nk_result NK_CALL nk_surface_set_frame_mode(nk_handle handle, nk_surface_frame_mode mode) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    if (mode != NK_SURFACE_FRAME_CONTINUOUS && mode != NK_SURFACE_FRAME_ON_DEMAND) {
        nk::core::set_error("unknown graphics surface frame mode");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    auto resource = surface(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    resource->frame_requests.set_continuous(mode == NK_SURFACE_FRAME_CONTINUOUS);
    return NK_OK;
}

/* A hint for backends that can show one frame while drawing the next; this one does not. */
nk_result NK_CALL nk_surface_set_frame_overlap(nk_handle handle, nk_bool) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    if (!surface(handle))
        return NK_ERROR_INVALID_HANDLE;
    return NK_OK;
}

nk_result NK_CALL nk_surface_request_frame(nk_handle handle) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    auto resource = surface(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    resource->frame_requests.request();
    return NK_OK;
}

nk_result NK_CALL nk_surface_get_framebuffer_size(nk_handle handle, int32_t *out_width,
                                                  int32_t *out_height) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    auto resource = surface(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    if (!out_width || !out_height)
        return NK_ERROR_INVALID_ARGUMENT;
    if (!resource->window)
        return NK_ERROR_INVALID_REQUEST;
    *out_width = resource->framebuffer_width;
    *out_height = resource->framebuffer_height;
    return NK_OK;
}

nk_result NK_CALL nk_surface_get_frame_target(nk_handle handle,
                                              nk_surface_frame_target *out_target) {
    if (const auto thread = require_thread(); thread != NK_OK)
        return thread;
    if (!nk::core::surface_frame_target_output_valid(out_target)) {
        nk::core::set_error("frame target output is missing or too small");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    auto resource = surface(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    int32_t width = 0;
    int32_t height = 0;
    if (const auto result = nk_surface_get_framebuffer_size(handle, &width, &height);
        result != NK_OK)
        return result;
    nk_graphics_proc proc = nullptr;
    if (const auto result = nk_surface_get_proc_address(handle, "glGetIntegerv", &proc);
        result != NK_OK)
        return result;
    using GlGetIntegerv = void (*)(unsigned int, int *);
    auto get_integerv = reinterpret_cast<GlGetIntegerv>(proc);
    int framebuffer = 0;
    get_integerv(0x8CA6u, &framebuffer); // GL_DRAW_FRAMEBUFFER_BINDING
    nk_surface_frame_target target{};
    target.struct_size = out_target->struct_size;
    target.api = resource->api;
    target.width = width;
    target.height = height;
    target.native_target = static_cast<uint64_t>(static_cast<uint32_t>(framebuffer));
    target.native_device = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(resource->display));
    target.native_context = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(resource->context));
    target.native_present_target = static_cast<uint64_t>(
        reinterpret_cast<uintptr_t>(resource->surface.load(std::memory_order_acquire)));
    target.reserved[0] = resource->context_generation.load(std::memory_order_acquire);
    auto device_surface = resource.get();
    while (device_surface->shared_surface)
        device_surface = device_surface->shared_surface.get();
    target.device.id = device_surface->handle;
    nk::core::write_surface_frame_target(out_target, target);
    if (nk::core::render_executor_physical()) {
        const auto display = resource->display;
        if (!eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT)) {
            nk::core::set_error("could not release the Android EGL frame target");
            return NK_ERROR_UNKNOWN;
        }
    }
    return NK_OK;
}

nk_result NK_CALL nk_surface_get_proc_address(nk_handle handle, const char *name,
                                              nk_graphics_proc *out_proc) {
    if (!name || !*name || !out_proc)
        return NK_ERROR_INVALID_ARGUMENT;
    *out_proc = nullptr;
    if (const auto result = nk_surface_make_current(handle); result != NK_OK)
        return result;
    void *address = reinterpret_cast<void *>(eglGetProcAddress(name));
    static void *gles = dlopen("libGLESv2.so", RTLD_LAZY | RTLD_LOCAL);
    if (!address && gles)
        address = dlsym(gles, name);
    if (!address) {
        nk::core::set_error("OpenGL ES procedure is unavailable");
        return NK_ERROR_UNSUPPORTED;
    }
    *out_proc = reinterpret_cast<nk_graphics_proc>(address);
    return NK_OK;
}

nk_result NK_CALL nk_webview_create(nk_handle parent, const nk_webview_options *options,
                                    nk_handle *out_webview) {
    return nk::core::result_boundary(
        "unexpected error while creating an Android WebView", [&]() -> nk_result {
            const auto thread = require_thread();
            if (thread != NK_OK)
                return thread;
            auto parent_resource = host(parent);
            if (!parent_resource) {
                nk::core::set_error("Android WebView parent is not a mobile host");
                return NK_ERROR_INVALID_HANDLE;
            }
            if (!options || options->struct_size < sizeof(nk_webview_options) || !out_webview ||
                options->width <= 0 || options->height <= 0) {
                nk::core::set_error("invalid Android WebView options");
                return NK_ERROR_INVALID_ARGUMENT;
            }
            *out_webview = NK_INVALID_HANDLE;
            auto resource = std::make_shared<AndroidWebView>();
            resource->host = parent;
            resource->navigation_policy = (options->flags & NK_WEBVIEW_NAVIGATION_POLICY) != 0;
            const auto handle =
                nk::core::handles().insert(nk::core::ResourceType::webview, resource);
            if (!handle)
                return NK_ERROR_OUT_OF_MEMORY;
            resource->handle = handle;

            auto *env = environment();
            auto *bridge = env ? bridge_class(env) : nullptr;
            if (!env || !bridge) {
                nk::core::handles().erase(handle, nk::core::ResourceType::webview);
                return NK_ERROR_UNKNOWN;
            }
            auto method = env->GetStaticMethodID(
                bridge, "create",
                "(Landroid/view/ViewGroup;JIIIIILjava/lang/String;)Landroid/webkit/WebView;");
            auto url = from_utf8(env, options->initial_url);
            jobject view =
                method
                    ? env->CallStaticObjectMethod(
                          bridge, method, parent_resource->view_group, static_cast<jlong>(handle),
                          static_cast<jint>(options->flags), static_cast<jint>(options->x),
                          static_cast<jint>(options->y), static_cast<jint>(options->width),
                          static_cast<jint>(options->height), url)
                    : nullptr;
            if (url)
                env->DeleteLocalRef(url);
            env->DeleteLocalRef(bridge);
            if (!method || clear_java_exception(env, "Android WebView creation failed") || !view) {
                nk::core::handles().erase(handle, nk::core::ResourceType::webview);
                return NK_ERROR_UNKNOWN;
            }
            resource->view = env->NewGlobalRef(view);
            if (!resource->view) {
                jvalue arguments[1]{};
                arguments[0].l = view;
                java_void_webview(resource, "destroy", "(Landroid/webkit/WebView;)V", arguments);
                env->DeleteLocalRef(view);
                nk::core::handles().erase(handle, nk::core::ResourceType::webview);
                return NK_ERROR_OUT_OF_MEMORY;
            }
            env->DeleteLocalRef(view);
            webviews.emplace(handle, resource);
            *out_webview = handle;
            nk::core::QueuedEvent ready;
            ready.kind = NK_EVENT_WEBVIEW_READY;
            ready.source = handle;
            nk::core::push_event(std::move(ready));
            return NK_OK;
        });
}

nk_result NK_CALL nk_webview_destroy(nk_handle handle) {
    const auto thread = require_thread();
    return thread == NK_OK ? destroy_webview(handle) : thread;
}

nk_result NK_CALL nk_webview_show(nk_handle handle, uint32_t visible) {
    const auto thread = require_thread();
    auto resource = webview(handle);
    if (thread != NK_OK)
        return thread;
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    jvalue arguments[2]{};
    arguments[0].l = resource->view;
    arguments[1].z = visible ? JNI_TRUE : JNI_FALSE;
    return java_void_webview(resource, "show", "(Landroid/webkit/WebView;Z)V", arguments);
}

nk_result NK_CALL nk_webview_set_bounds(nk_handle handle, int32_t x, int32_t y, int32_t width,
                                        int32_t height) {
    const auto thread = require_thread();
    auto resource = webview(handle);
    if (thread != NK_OK)
        return thread;
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    if (width <= 0 || height <= 0)
        return NK_ERROR_INVALID_ARGUMENT;
    jvalue arguments[5]{};
    arguments[0].l = resource->view;
    arguments[1].i = x;
    arguments[2].i = y;
    arguments[3].i = width;
    arguments[4].i = height;
    return java_void_webview(resource, "setBounds", "(Landroid/webkit/WebView;IIII)V", arguments);
}

nk_result NK_CALL nk_webview_navigate(nk_handle handle, const char *url) {
    const auto thread = require_thread();
    auto resource = webview(handle);
    if (thread != NK_OK)
        return thread;
    if (!resource || !url)
        return !resource ? NK_ERROR_INVALID_HANDLE : NK_ERROR_INVALID_ARGUMENT;
    auto *env = environment();
    auto value = from_utf8(env, url);
    jvalue arguments[3]{};
    arguments[0].l = resource->view;
    arguments[1].l = value;
    arguments[2].z = JNI_FALSE;
    const auto result = java_void_webview(
        resource, "navigate", "(Landroid/webkit/WebView;Ljava/lang/String;Z)V", arguments);
    env->DeleteLocalRef(value);
    return result;
}

nk_result NK_CALL nk_webview_set_html(nk_handle handle, const char *html, const char *base_url) {
    const auto thread = require_thread();
    auto resource = webview(handle);
    if (thread != NK_OK)
        return thread;
    if (!resource || !html)
        return !resource ? NK_ERROR_INVALID_HANDLE : NK_ERROR_INVALID_ARGUMENT;
    auto *env = environment();
    auto html_value = from_utf8(env, html);
    auto base_value = from_utf8(env, base_url);
    jvalue arguments[3]{};
    arguments[0].l = resource->view;
    arguments[1].l = html_value;
    arguments[2].l = base_value;
    const auto result = java_void_webview(
        resource, "setHtml", "(Landroid/webkit/WebView;Ljava/lang/String;Ljava/lang/String;)V",
        arguments);
    env->DeleteLocalRef(html_value);
    if (base_value)
        env->DeleteLocalRef(base_value);
    return result;
}

static nk_result android_webview_history_query(nk_handle handle, const char *method_name,
                                               uint32_t *out_value) {
    const auto thread = require_thread();
    auto resource = webview(handle);
    if (thread != NK_OK)
        return thread;
    if (!resource || !out_value)
        return !resource ? NK_ERROR_INVALID_HANDLE : NK_ERROR_INVALID_ARGUMENT;
    auto *env = environment();
    auto *bridge = env ? bridge_class(env) : nullptr;
    if (!env || !bridge)
        return NK_ERROR_UNKNOWN;
    auto method = env->GetStaticMethodID(bridge, method_name, "(Landroid/webkit/WebView;)Z");
    const auto value = method && env->CallStaticBooleanMethod(bridge, method, resource->view);
    env->DeleteLocalRef(bridge);
    if (!method || clear_java_exception(env, "Android WebView history query failed"))
        return NK_ERROR_UNKNOWN;
    *out_value = value ? 1u : 0u;
    return NK_OK;
}

static nk_result android_webview_command(nk_handle handle, const char *method_name) {
    const auto thread = require_thread();
    auto resource = webview(handle);
    if (thread != NK_OK)
        return thread;
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    jvalue arguments[1]{};
    arguments[0].l = resource->view;
    return java_void_webview(resource, method_name, "(Landroid/webkit/WebView;)V", arguments);
}
nk_result NK_CALL nk_webview_can_go_back(nk_handle handle, uint32_t *out_can_go_back) {
    return android_webview_history_query(handle, "canGoBack", out_can_go_back);
}

nk_result NK_CALL nk_webview_can_go_forward(nk_handle handle, uint32_t *out_can_go_forward) {
    return android_webview_history_query(handle, "canGoForward", out_can_go_forward);
}

nk_result NK_CALL nk_webview_go_back(nk_handle handle) {
    return android_webview_command(handle, "goBack");
}

nk_result NK_CALL nk_webview_go_forward(nk_handle handle) {
    return android_webview_command(handle, "goForward");
}

nk_result NK_CALL nk_webview_reload(nk_handle handle) {
    return android_webview_command(handle, "reload");
}

nk_result NK_CALL nk_webview_stop(nk_handle handle) {
    return android_webview_command(handle, "stop");
}

nk_result NK_CALL nk_webview_eval(nk_handle handle, const char *script,
                                  nk_request_id *out_request) {
    const auto thread = require_thread();
    auto resource = webview(handle);
    if (thread != NK_OK)
        return thread;
    if (!resource || !script || !out_request)
        return !resource ? NK_ERROR_INVALID_HANDLE : NK_ERROR_INVALID_ARGUMENT;
    const auto request = nk::core::next_request_id();
    auto *env = environment();
    auto value = from_utf8(env, script);
    jvalue arguments[3]{};
    arguments[0].l = resource->view;
    arguments[1].j = static_cast<jlong>(request);
    arguments[2].l = value;
    evaluations.emplace(request, handle);
    const auto result = java_void_webview(
        resource, "evaluate", "(Landroid/webkit/WebView;JLjava/lang/String;)V", arguments);
    env->DeleteLocalRef(value);
    if (result != NK_OK) {
        evaluations.erase(request);
        return result;
    }
    *out_request = request;
    return NK_OK;
}

nk_result NK_CALL nk_webview_navigation_decide(nk_request_id request, uint32_t allow) {
    const auto thread = require_thread();
    if (thread != NK_OK)
        return thread;
    const auto found = navigation_decisions.find(request);
    if (found == navigation_decisions.end())
        return NK_ERROR_INVALID_REQUEST;
    const auto decision = std::move(found->second);
    navigation_decisions.erase(found);
    if (!allow)
        return NK_OK;
    auto resource = webview(decision.webview);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    auto *env = environment();
    auto value = from_utf8(env, decision.url.c_str());
    jvalue arguments[3]{};
    arguments[0].l = resource->view;
    arguments[1].l = value;
    arguments[2].z = JNI_TRUE;
    const auto result = java_void_webview(
        resource, "navigate", "(Landroid/webkit/WebView;Ljava/lang/String;Z)V", arguments);
    env->DeleteLocalRef(value);
    return result;
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnSurfaceCreated(
    JNIEnv *env, jclass, jlong handle_value, jobject java_surface) {
    auto resource = surface(static_cast<nk_handle>(handle_value));
    if (!resource || !java_surface)
        return;
    release_surface_window(*resource);
    if (resource->frame_prepared.load(std::memory_order_acquire)) {
        if (resource->pending_surface)
            env->DeleteGlobalRef(resource->pending_surface);
        resource->pending_surface = env->NewGlobalRef(java_surface);
        resource->surface_destroy_pending.store(true, std::memory_order_release);
        return;
    }
    if (resource->context_lost.load(std::memory_order_acquire))
        (void)recreate_egl_context(*resource);
    if (!attach_surface_window(*resource, env, java_surface))
        return;
    emit_surface_ready(*resource);
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnSurfaceChanged(
    JNIEnv *, jclass, jlong handle_value, jint width, jint height, jint framebuffer_width,
    jint framebuffer_height) {
    auto resource = surface(static_cast<nk_handle>(handle_value));
    if (!resource)
        return;
    resource->width = width;
    resource->height = height;
    if (resource->frame_prepared.load(std::memory_order_acquire)) {
        resource->pending_framebuffer_width.store(framebuffer_width, std::memory_order_relaxed);
        resource->pending_framebuffer_height.store(framebuffer_height, std::memory_order_relaxed);
        resource->resize_pending.store(true, std::memory_order_release);
    } else {
        resource->framebuffer_width = framebuffer_width;
        resource->framebuffer_height = framebuffer_height;
    }
    const nk_surface_resize_event payload{width, height, framebuffer_width, framebuffer_height};
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_SURFACE_RESIZE;
    event.source = resource->handle;
    event.data = bytes_of(payload);
    nk::core::push_event(std::move(event));
}

JNIEXPORT void JNICALL
Java_io_nativekit_NativeKitBridge_nativeOnSurfaceDestroyed(JNIEnv *, jclass, jlong handle_value) {
    auto resource = surface(static_cast<nk_handle>(handle_value));
    if (resource)
        release_surface_window(*resource);
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnSurfaceFrame(JNIEnv *, jclass,
                                                                              jlong handle_value) {
    nk::core::callback_boundary([&] {
        const auto handle = static_cast<nk_handle>(handle_value);
        auto resource = surface(handle);
        if (!resource || resource->destroying || !resource->frame_callback ||
            resource->api != NK_GRAPHICS_OPENGL_ES ||
            resource->surface.load(std::memory_order_acquire) == EGL_NO_SURFACE ||
            resource->frame_prepared.load(std::memory_order_acquire) ||
            resource->surface_destroy_pending.load(std::memory_order_acquire) ||
            resource->framebuffer_width <= 0 || resource->framebuffer_height <= 0)
            return;
        /* The Java surface keeps posting frames; on-demand surfaces skip them. */
        if (!resource->frame_requests.should_draw())
            return;
        /* Keep the request until the frame before it ends: a surface has one open frame at a time.
         */
        if (nk::core::surface_has_open_frame(handle))
            return;
        resource->frame_requests.begin_frame();
        if (nk_surface_make_current(handle) != NK_OK)
            return;
        resource = surface(handle);
        if (!resource || resource->surface.load(std::memory_order_acquire) == EGL_NO_SURFACE ||
            resource->surface_destroy_pending.load(std::memory_order_acquire)) {
            /* make_current() prepared a legacy frame; close it even when a
               lifecycle callback won the race before user code ran. */
            if (resource && resource->surface.load(std::memory_order_acquire) != EGL_NO_SURFACE &&
                resource->frame_prepared.load(std::memory_order_acquire))
                (void)nk_surface_present(handle);
            return;
        }
        if (resource->destroying || !resource->frame_callback) {
            if (resource->frame_prepared.load(std::memory_order_acquire))
                (void)nk_surface_present(handle);
            return;
        }
        // TODO(trace): draw through nk::core::run_surface_frame (core/surface_frame.hpp), as
        // Windows and GTK do, so each drawn frame is an nk.frame zone.
        const auto callback = resource->frame_callback;
        void *user_data = resource->frame_user_data;
        callback(handle, resource->framebuffer_width, resource->framebuffer_height, user_data);
        resource = surface(handle);
        if (resource && resource->surface.load(std::memory_order_acquire) != EGL_NO_SURFACE &&
            resource->frame_prepared.load(std::memory_order_acquire))
            nk_surface_present(handle);
    });
}

// TODO(trace): also set QueuedEvent::os_time_ns on each such event, which nk_poll_event reports.
// Send NK_TRACE_EVENT (core/trace.hpp) for each key, pointer button and pointer move these bridge
// calls queue, as the Windows and GTK backends do. The Java side must pass the event time:
// MotionEvent.getEventTimeNanos() and KeyEvent.getEventTime() count on CLOCK_MONOTONIC, which
// should be nk_time_now_ns()'s clock on Android (check it).
JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnTouch(
    JNIEnv *, jclass, jlong handle_value, jint pointer_id, jint action, jint tool, jfloat x,
    jfloat y, jfloat pressure, jfloat tilt_x, jfloat tilt_y, jint modifiers) {
    auto resource = surface(static_cast<nk_handle>(handle_value));
    if (!resource)
        return;
    const nk_touch_event payload{static_cast<uint32_t>(pointer_id),
                                 static_cast<nk_touch_action>(action),
                                 static_cast<nk_touch_tool>(tool),
                                 static_cast<nk_modifiers>(modifiers),
                                 x,
                                 y,
                                 pressure,
                                 tilt_x,
                                 tilt_y,
                                 0};
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_TOUCH;
    event.source = resource->handle;
    event.data = bytes_of(payload);
    nk::core::push_event(std::move(event));
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnPointerMove(JNIEnv *, jclass,
                                                                             jlong handle_value,
                                                                             jfloat x, jfloat y) {
    auto resource = surface(static_cast<nk_handle>(handle_value));
    if (!resource)
        return;
    resource->pointer_x = x;
    resource->pointer_y = y;
    const nk_pointer_move_event payload{x, y};
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_POINTER_MOVE;
    event.source = resource->handle;
    event.data = bytes_of(payload);
    nk::core::push_event(std::move(event));
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnPointerEnter(JNIEnv *, jclass,
                                                                              jlong handle_value,
                                                                              jboolean entered) {
    auto resource = surface(static_cast<nk_handle>(handle_value));
    if (!resource)
        return;
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_POINTER_ENTER;
    event.source = resource->handle;
    event.flags = entered ? 1u : 0u;
    nk::core::push_event(std::move(event));
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnPointerButton(
    JNIEnv *, jclass, jlong handle_value, jint button, jboolean pressed, jint modifiers, jfloat x,
    jfloat y) {
    auto resource = surface(static_cast<nk_handle>(handle_value));
    if (!resource || button < 0 || button > NK_POINTER_BUTTON_LAST)
        return;
    const auto action = pressed ? NK_INPUT_PRESS : NK_INPUT_RELEASE;
    resource->pointer_buttons[static_cast<std::size_t>(button)] = action;
    resource->pointer_x = x;
    resource->pointer_y = y;
    const nk_pointer_button_event payload{static_cast<nk_pointer_button>(button),
                                          action,
                                          static_cast<nk_modifiers>(modifiers),
                                          0,
                                          x,
                                          y};
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_POINTER_BUTTON;
    event.source = resource->handle;
    event.data = bytes_of(payload);
    nk::core::push_event(std::move(event));
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnPointerScroll(JNIEnv *, jclass,
                                                                               jlong handle_value,
                                                                               jfloat x, jfloat y) {
    auto resource = surface(static_cast<nk_handle>(handle_value));
    if (!resource)
        return;
    constexpr double logical_pixels_per_scroll_unit = 40.0;
    const nk_pointer_scroll_event payload{x * logical_pixels_per_scroll_unit,
                                          y * logical_pixels_per_scroll_unit,
                                          NK_SCROLL_SOURCE_UNKNOWN, 0};
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_POINTER_SCROLL;
    event.source = resource->handle;
    event.data = bytes_of(payload);
    nk::core::push_event(std::move(event));
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnKey(JNIEnv *, jclass,
                                                                     jlong handle_value, jint key,
                                                                     jint scancode, jint action,
                                                                     jint modifiers) {
    auto resource = surface(static_cast<nk_handle>(handle_value));
    if (!resource || key < 0 || key > NK_KEY_LAST)
        return;
    resource->keys[static_cast<std::size_t>(key)] = static_cast<nk_input_action>(action);
    const nk_key_event payload{static_cast<nk_key>(key), static_cast<uint32_t>(scancode),
                               static_cast<nk_input_action>(action),
                               static_cast<nk_modifiers>(modifiers)};
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_KEY;
    event.source = resource->handle;
    event.data = bytes_of(payload);
    nk::core::push_event(std::move(event));
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnText(JNIEnv *, jclass,
                                                                      jlong handle_value,
                                                                      jint codepoint) {
    auto resource = surface(static_cast<nk_handle>(handle_value));
    if (!resource || codepoint <= 0 || codepoint > 0x10ffff ||
        (codepoint >= 0xd800 && codepoint <= 0xdfff))
        return;
    const nk_text_input_event payload{static_cast<uint32_t>(codepoint), 0};
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_TEXT_INPUT;
    event.source = resource->handle;
    event.data = bytes_of(payload);
    nk::core::push_event(std::move(event));
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnTextEdit(
    JNIEnv *env, jclass, jlong handle_value, jint action, jstring text, jint replace_start,
    jint replace_end, jint selection_start, jint selection_end, jint composition_start,
    jint composition_end) {
    auto resource = surface(static_cast<nk_handle>(handle_value));
    if (!resource || action < NK_TEXT_EDIT_COMPOSE || action > NK_TEXT_EDIT_SET_COMPOSITION)
        return;
    const auto value = to_utf8(env, text);
    nk_text_edit_event payload{};
    payload.action = static_cast<nk_text_edit_action>(action);
    payload.text_offset = value.empty() ? 0u : sizeof(payload);
    payload.text_length = static_cast<uint32_t>(value.size());
    auto position = [](jint input) -> nk_text_position {
        return input < 0 ? NK_TEXT_POSITION_NONE : static_cast<nk_text_position>(input);
    };
    payload.replace_start = position(replace_start);
    payload.replace_end = position(replace_end);
    payload.selection_start = position(selection_start);
    payload.selection_end = position(selection_end);
    payload.composition_start = position(composition_start);
    payload.composition_end = position(composition_end);
    payload.history_kind = nk::core::infer_text_edit_history_kind(
        payload.action, resource->text_input_state.selection_start,
        resource->text_input_state.selection_end, payload.replace_start, payload.replace_end,
        resource->text_input_state.composition_start != NK_TEXT_POSITION_NONE);
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_TEXT_EDIT;
    event.source = resource->handle;
    event.data.resize(sizeof(payload) + value.size() + (value.empty() ? 0u : 1u));
    std::memcpy(event.data.data(), &payload, sizeof(payload));
    if (!value.empty())
        std::memcpy(event.data.data() + sizeof(payload), value.c_str(), value.size() + 1);
    nk::core::push_event(std::move(event));
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnAccessibilityAction(
    JNIEnv *env, jclass, jlong handle_value, jint node, jint action, jstring value,
    jint selection_start, jint selection_end, jint granularity) {
    auto resource = surface(static_cast<nk_handle>(handle_value));
    if (!resource || node <= 0 || action < NK_ACCESSIBILITY_ACTION_ACTIVATE ||
        action > NK_ACCESSIBILITY_ACTION_MOVE_PREVIOUS)
        return;
    const auto text = to_utf8(env, value);
    nk_accessibility_action_event payload{};
    payload.node_id = static_cast<nk_accessibility_node_id>(node);
    payload.action = static_cast<nk_accessibility_action>(action);
    payload.value_offset = text.empty() ? 0u : sizeof(payload);
    payload.value_length = static_cast<uint32_t>(text.size());
    auto position = [](jint input) -> nk_accessibility_text_position {
        return input < 0 ? NK_ACCESSIBILITY_TEXT_POSITION_NONE
                         : static_cast<nk_accessibility_text_position>(input);
    };
    payload.selection_start = position(selection_start);
    payload.selection_end = position(selection_end);
    payload.granularity =
        granularity > 0 ? static_cast<nk_accessibility_text_granularity>(granularity) : 0;
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_ACCESSIBILITY_ACTION;
    event.source = resource->handle;
    event.data.resize(sizeof(payload) + text.size() + (text.empty() ? 0u : 1u));
    std::memcpy(event.data.data(), &payload, sizeof(payload));
    if (!text.empty())
        std::memcpy(event.data.data() + sizeof(payload), text.c_str(), text.size() + 1);
    nk::core::push_event(std::move(event));
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnGamepadAxis(JNIEnv *, jclass,
                                                                             jlong handle_value,
                                                                             jint device, jint axis,
                                                                             jfloat value) {
    auto resource = surface(static_cast<nk_handle>(handle_value));
    auto controller = joystick_device(device);
    if (!resource || !controller || axis < 0 || axis >= NK_GAMEPAD_AXIS_COUNT)
        return;
    controller->axes[static_cast<std::size_t>(axis)] = value;
    const nk_joystick_axis_event raw{static_cast<uint32_t>(axis), value};
    nk::core::QueuedEvent raw_event;
    raw_event.kind = NK_EVENT_JOYSTICK_AXIS;
    raw_event.source = controller->handle;
    raw_event.data = bytes_of(raw);
    nk::core::push_event(std::move(raw_event));
    nk::core::gamepad_events::update(controller->handle, true);
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnGamepadButton(
    JNIEnv *, jclass, jlong handle_value, jint device, jint button, jboolean pressed) {
    auto resource = surface(static_cast<nk_handle>(handle_value));
    auto controller = joystick_device(device);
    if (!resource || !controller || button < 0 || button >= NK_GAMEPAD_BUTTON_COUNT)
        return;
    controller->buttons[static_cast<std::size_t>(button)] = pressed ? 1u : 0u;
    const nk_joystick_button_event raw{static_cast<uint32_t>(button), pressed ? 1u : 0u};
    nk::core::QueuedEvent raw_event;
    raw_event.kind = NK_EVENT_JOYSTICK_BUTTON;
    raw_event.source = controller->handle;
    raw_event.data = bytes_of(raw);
    nk::core::push_event(std::move(raw_event));
    nk::core::gamepad_events::update(controller->handle, true);
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnGamepadConnected(
    JNIEnv *env, jclass, jint device, jstring name, jstring descriptor) {
    const auto device_name = to_utf8(env, name);
    const auto device_descriptor = to_utf8(env, descriptor);
    if (auto existing = joystick_device(device)) {
        existing->name = device_name;
        existing->guid = controller_guid(device_descriptor);
        return;
    }
    auto resource = std::make_shared<AndroidJoystick>();
    resource->device_id = device;
    resource->name = device_name.empty() ? "Android game controller" : device_name;
    resource->guid = controller_guid(device_descriptor);
    resource->handle = nk::core::handles().insert(nk::core::ResourceType::joystick, resource);
    if (!resource->handle)
        return;
    joysticks.emplace(device, resource);
    nk::core::gamepad_events::update(resource->handle, false);
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_JOYSTICK_CONNECTED;
    event.source = resource->handle;
    nk::core::push_event(std::move(event));
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnGamepadDisconnected(JNIEnv *,
                                                                                     jclass,
                                                                                     jint device) {
    const auto found = joysticks.find(device);
    if (found == joysticks.end())
        return;
    const auto handle = found->second->handle;
    (void)nk::core::haptics_backend::stop_gamepad_rumble(handle);
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_JOYSTICK_DISCONNECTED;
    event.source = handle;
    nk::core::push_event(std::move(event));
    nk::core::gamepad_events::disconnect(handle);
    nk::core::handles().erase(handle, nk::core::ResourceType::joystick);
    joysticks.erase(found);
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnSensor(JNIEnv *, jclass,
                                                                        jlong handle_value,
                                                                        jint type, jfloat x,
                                                                        jfloat y, jfloat z,
                                                                        jfloat w, jint accuracy) {
    nk_sensor_type native_type = 0;
    switch (type) {
    case 1:
        native_type = NK_SENSOR_ACCELEROMETER;
        break;
    case 4:
        native_type = NK_SENSOR_GYROSCOPE;
        break;
    case 2:
        native_type = NK_SENSOR_MAGNETOMETER;
        break;
    case 9:
        native_type = NK_SENSOR_GRAVITY;
        break;
    case 10:
        native_type = NK_SENSOR_LINEAR_ACCELERATION;
        break;
    case 11:
        native_type = NK_SENSOR_ROTATION_VECTOR;
        break;
    default:
        return;
    }
    const nk_sensor_accuracy native_accuracy = accuracy < 0    ? NK_SENSOR_ACCURACY_UNAVAILABLE
                                               : accuracy == 0 ? NK_SENSOR_ACCURACY_UNRELIABLE
                                               : accuracy == 1 ? NK_SENSOR_ACCURACY_LOW
                                               : accuracy == 2 ? NK_SENSOR_ACCURACY_MEDIUM
                                                               : NK_SENSOR_ACCURACY_HIGH;
    const float values[4] = {x, y, z, w};
    nk::core::sensor_publish(static_cast<nk_sensor>(handle_value), native_type, values,
                             native_accuracy);
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitHost_nativeInitialize(JNIEnv *env, jclass) {
    nk_init_options options{};
    options.struct_size = sizeof(options);
    options.api_version = NK_API_VERSION;
    const auto result = nk_init(&options);
    if (result != NK_OK && result != NK_ERROR_ALREADY_INITIALIZED) {
        auto exception = env->FindClass("java/lang/IllegalStateException");
        env->ThrowNew(exception, nk_last_error());
        env->DeleteLocalRef(exception);
    }
}

JNIEXPORT jlong JNICALL Java_io_nativekit_NativeKitHost_nativeAttach(JNIEnv *env, jclass,
                                                                     jobject container) {
    nk_mobile_host_options options{};
    options.struct_size = sizeof(options);
    options.kind = NK_MOBILE_HOST_ANDROID_VIEW_GROUP;
    options.platform_context = reinterpret_cast<uintptr_t>(env);
    options.native_view = reinterpret_cast<uintptr_t>(container);
    nk_handle result = NK_INVALID_HANDLE;
    if (nk_mobile_host_attach(&options, &result) != NK_OK)
        return 0;
    return static_cast<jlong>(result);
}

JNIEXPORT jlong JNICALL Java_io_nativekit_NativeKitHost_nativeCreateSurface(JNIEnv *, jclass,
                                                                            jlong host_handle,
                                                                            jint width,
                                                                            jint height) {
    nk_surface_options options{};
    options.struct_size = sizeof(options);
    options.api = NK_GRAPHICS_OPENGL_ES;
    options.width = width;
    options.height = height;
    nk_surface result = NK_INVALID_HANDLE;
    return nk_surface_create(static_cast<nk_handle>(host_handle), &options, &result) == NK_OK
               ? static_cast<jlong>(result)
               : 0;
}

JNIEXPORT jint JNICALL Java_io_nativekit_NativeKitHost_nativeSetSurfaceBounds(JNIEnv *, jclass,
                                                                              jlong surface_handle,
                                                                              jint width,
                                                                              jint height) {
    return nk_surface_set_bounds(static_cast<nk_surface>(surface_handle), 0, 0, width, height);
}

JNIEXPORT jint JNICALL Java_io_nativekit_NativeKitHost_nativeSetSurfaceVisible(JNIEnv *, jclass,
                                                                               jlong surface_handle,
                                                                               jboolean visible) {
    return nk_surface_show(static_cast<nk_surface>(surface_handle), visible == JNI_TRUE ? 1 : 0);
}

JNIEXPORT jint JNICALL Java_io_nativekit_NativeKitHost_nativeProbeSurfaceFrame(JNIEnv *, jclass,
                                                                               jlong surface_handle,
                                                                               jint delay_ms) {
    nk_surface_frame frame = NK_INVALID_HANDLE;
    nk_surface_frame_target target{};
    target.struct_size = sizeof(target);
    const auto acquired =
        nk_surface_acquire_frame(static_cast<nk_surface>(surface_handle), &frame, &target);
    if (acquired != NK_OK)
        return acquired;
    auto *probe = new (std::nothrow) AndroidFrameProbe{};
    if (!probe) {
        (void)nk_surface_cancel_frame(frame);
        return NK_ERROR_OUT_OF_MEMORY;
    }
    probe->frame = frame;
    probe->target = target;
    probe->delay_ms = delay_ms > 0 ? static_cast<uint32_t>(delay_ms) : 0;
    const auto queued = nk::core::dispatch_to_render(
        &run_android_frame_probe, probe, &discard_android_frame_probe, sizeof(AndroidFrameProbe));
    if (queued != NK_OK) {
        (void)nk_surface_cancel_frame(frame);
        delete probe;
        return queued;
    }
    return NK_OK;
}

JNIEXPORT jint JNICALL Java_io_nativekit_NativeKitHost_nativeProbeSurfaceFrameSize(
    JNIEnv *, jclass, jlong surface_handle, jint framebuffer_width, jint framebuffer_height) {
    nk_surface_frame frame = NK_INVALID_HANDLE;
    nk_surface_frame_target target{};
    target.struct_size = sizeof(target);
    const auto acquired =
        nk_surface_acquire_frame(static_cast<nk_surface>(surface_handle), &frame, &target);
    if (acquired != NK_OK)
        return acquired;
    const bool matches = target.width == framebuffer_width && target.height == framebuffer_height;
    const auto canceled = nk_surface_cancel_frame(frame);
    return canceled != NK_OK ? canceled : matches ? NK_OK : NK_ERROR_INVALID_REQUEST;
}

JNIEXPORT jint JNICALL Java_io_nativekit_NativeKitHost_nativeRenderThreadProbe(JNIEnv *, jclass) {
    return last_android_render_probe_status.load(std::memory_order_acquire);
}

JNIEXPORT jint JNICALL
Java_io_nativekit_NativeKitHost_nativeRenderSurfaceApiViolationProbe(JNIEnv *, jclass) {
    const auto violations =
        last_android_render_surface_api_violations.load(std::memory_order_acquire);
    return violations > static_cast<uint64_t>(INT32_MAX) ? INT32_MAX
                                                         : static_cast<jint>(violations);
}

JNIEXPORT jint JNICALL Java_io_nativekit_NativeKitHost_nativeDestroySurface(JNIEnv *, jclass,
                                                                            jlong surface_handle) {
    return nk_surface_destroy(static_cast<nk_surface>(surface_handle));
}

JNIEXPORT jlong JNICALL Java_io_nativekit_NativeKitHost_nativeCreateWebView(JNIEnv *env, jclass,
                                                                            jlong host_handle,
                                                                            jint width, jint height,
                                                                            jstring initial_url) {
    const auto url = to_utf8(env, initial_url);
    nk_webview_options options{};
    options.struct_size = sizeof(options);
    options.width = width;
    options.height = height;
    options.initial_url = initial_url ? url.c_str() : nullptr;
    nk_handle result = NK_INVALID_HANDLE;
    const auto status = nk_webview_create(static_cast<nk_handle>(host_handle), &options, &result);
    return status == NK_OK ? static_cast<jlong>(result) : 0;
}

JNIEXPORT jboolean JNICALL Java_io_nativekit_NativeKitHost_nativeHandleBack(JNIEnv *, jclass,
                                                                            jlong handle) {
    uint32_t can_go_back = 0;
    if (nk_webview_can_go_back(static_cast<nk_handle>(handle), &can_go_back) != NK_OK ||
        !can_go_back)
        return JNI_FALSE;
    return nk_webview_go_back(static_cast<nk_handle>(handle)) == NK_OK ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitHost_nativeSetLifecycle(JNIEnv *, jclass,
                                                                          jlong handle,
                                                                          jint state) {
    nk_mobile_host_set_lifecycle(static_cast<nk_handle>(handle),
                                 static_cast<nk_mobile_lifecycle_state>(state));
}

JNIEXPORT jint JNICALL Java_io_nativekit_NativeKitHost_nativeDispatchIntent(JNIEnv *env, jclass,
                                                                            jlong handle,
                                                                            jobject intent) {
    nk_mobile_host_event event{};
    event.struct_size = sizeof(event);
    event.kind = NK_MOBILE_HOST_EVENT_ANDROID_INTENT;
    event.platform_context = reinterpret_cast<uintptr_t>(env);
    event.native_event = reinterpret_cast<uintptr_t>(intent);
    return nk_mobile_host_dispatch_event(static_cast<nk_handle>(handle), &event);
}

JNIEXPORT jint JNICALL Java_io_nativekit_NativeKitHost_nativeSetDropEnabled(JNIEnv *, jclass,
                                                                            jlong handle,
                                                                            jboolean enabled) {
    return nk_mobile_host_set_drop_enabled(static_cast<nk_handle>(handle),
                                           enabled == JNI_TRUE ? 1u : 0u);
}

JNIEXPORT jobject JNICALL Java_io_nativekit_NativeKitHost_nativePollEvent(JNIEnv *env, jclass) {
    jobject result = nullptr;
    nk::core::callback_boundary([&] {
        nk_event event{};
        event.struct_size = sizeof(event);
        if (nk_poll_event(&event) != NK_OK || event.kind == NK_EVENT_NONE)
            return;

        auto event_class = env->FindClass("io/nativekit/NativeKitEvent");
        auto constructor =
            event_class ? env->GetMethodID(event_class, "<init>", "(IJIJI[B)V") : nullptr;
        jbyteArray data = nullptr;
        if (event.data && event.data_size) {
            data = env->NewByteArray(static_cast<jsize>(event.data_size));
            if (data)
                env->SetByteArrayRegion(data, 0, static_cast<jsize>(event.data_size),
                                        static_cast<const jbyte *>(event.data));
        }
        if (constructor) {
            result = env->NewObject(
                event_class, constructor, static_cast<jint>(event.kind),
                static_cast<jlong>(event.source), static_cast<jint>(event.flags),
                static_cast<jlong>(event.request_id), static_cast<jint>(event.result), data);
        }
        if (data)
            env->DeleteLocalRef(data);
        if (event_class)
            env->DeleteLocalRef(event_class);
        nk_event_release(&event);
    });
    return result;
}

JNIEXPORT jint JNICALL Java_io_nativekit_NativeKitHost_nativeOpenUrl(JNIEnv *env, jclass,
                                                                     jstring url) {
    const auto value = to_utf8(env, url);
    return nk_shell_open_url(url ? value.c_str() : nullptr);
}

JNIEXPORT jint JNICALL Java_io_nativekit_NativeKitHost_nativeSetClipboardText(JNIEnv *env, jclass,
                                                                              jstring text) {
    const auto value = to_utf8(env, text);
    return nk_clipboard_set_text(text ? value.c_str() : nullptr);
}

JNIEXPORT jlong JNICALL Java_io_nativekit_NativeKitHost_nativeReadClipboardText(JNIEnv *, jclass) {
    nk_request_id request = NK_INVALID_REQUEST_ID;
    return nk_clipboard_read_text(&request) == NK_OK ? static_cast<jlong>(request) : 0;
}

JNIEXPORT jlong JNICALL Java_io_nativekit_NativeKitHost_nativeStartFileDialog(
    JNIEnv *env, jclass, jlong host_handle, jint command, jstring title, jstring suggested_name) {
    const auto title_value = to_utf8(env, title);
    const auto name_value = to_utf8(env, suggested_name);
    nk_file_dialog_options options{};
    options.struct_size = sizeof(options);
    options.title = title ? title_value.c_str() : nullptr;
    options.suggested_name = suggested_name ? name_value.c_str() : nullptr;
    nk_request_id request = NK_INVALID_REQUEST_ID;
    nk_result result = NK_ERROR_INVALID_ARGUMENT;
    if (command == static_cast<jint>(AndroidDialogCommand::open))
        result = nk_dialog_open_resource(static_cast<nk_handle>(host_handle), &options, &request);
    else if (command == static_cast<jint>(AndroidDialogCommand::save))
        result = nk_dialog_save_resource(static_cast<nk_handle>(host_handle), &options, &request);
    else if (command == static_cast<jint>(AndroidDialogCommand::directory))
        result = nk_dialog_select_resource_directory(static_cast<nk_handle>(host_handle), &options,
                                                     &request);
    return result == NK_OK ? static_cast<jlong>(request) : 0;
}

JNIEXPORT jint JNICALL Java_io_nativekit_NativeKitHost_nativeCancelDialog(JNIEnv *, jclass,
                                                                          jlong request) {
    return nk_dialog_cancel(static_cast<nk_request_id>(request));
}

JNIEXPORT jlong JNICALL Java_io_nativekit_NativeKitHost_nativeShowNotification(JNIEnv *env, jclass,
                                                                               jstring title,
                                                                               jstring body) {
    const auto title_value = to_utf8(env, title);
    const auto body_value = to_utf8(env, body);
    nk_notification_options options{};
    options.struct_size = sizeof(options);
    options.title = title ? title_value.c_str() : nullptr;
    options.body = body ? body_value.c_str() : nullptr;
    nk_request_id request = NK_INVALID_REQUEST_ID;
    return nk_notification_show(&options, &request) == NK_OK ? static_cast<jlong>(request) : 0;
}

JNIEXPORT jint JNICALL Java_io_nativekit_NativeKitHost_nativeCloseNotification(JNIEnv *, jclass,
                                                                               jlong request) {
    return nk_notification_close(static_cast<nk_request_id>(request));
}

JNIEXPORT jstring JNICALL Java_io_nativekit_NativeKitHost_nativeSystemDirectory(JNIEnv *env, jclass,
                                                                                jint kind) {
    uint32_t size = 0;
    if (nk_system_directory(static_cast<nk_system_directory_kind>(kind), nullptr, &size) !=
            NK_ERROR_BUFFER_TOO_SMALL ||
        size == 0)
        return nullptr;
    std::vector<char> value(size);
    return nk_system_directory(static_cast<nk_system_directory_kind>(kind), value.data(), &size) ==
                   NK_OK
               ? from_utf8(env, value.data())
               : nullptr;
}

JNIEXPORT jstring JNICALL Java_io_nativekit_NativeKitHost_nativeSystemLocale(JNIEnv *env, jclass) {
    uint32_t size = 0;
    if (nk_system_locale(nullptr, &size) != NK_ERROR_BUFFER_TOO_SMALL || size == 0)
        return nullptr;
    std::vector<char> value(size);
    return nk_system_locale(value.data(), &size) == NK_OK ? from_utf8(env, value.data()) : nullptr;
}

JNIEXPORT jint JNICALL Java_io_nativekit_NativeKitHost_nativeSystemAppearance(JNIEnv *, jclass) {
    nk_system_appearance appearance{};
    appearance.struct_size = sizeof(appearance);
    if (nk_system_get_appearance(&appearance) != NK_OK)
        return -1;
    const auto text_percent = static_cast<jint>(appearance.text_scale * 100.0f + 0.5f) & 0xffff;
    return static_cast<jint>(appearance.color_scheme | (appearance.high_contrast ? 0x100 : 0)) |
           (text_percent << 16);
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitHost_nativeDestroy(JNIEnv *, jclass,
                                                                     jlong handle) {
    nk_mobile_host_destroy(static_cast<nk_handle>(handle));
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnMessage(JNIEnv *env, jclass,
                                                                         jlong handle,
                                                                         jstring json) {
    nk::core::callback_boundary([&] {
        if (!webview(static_cast<nk_handle>(handle)))
            return;
        const auto value = to_utf8(env, json);
        emit_text(NK_EVENT_WEBVIEW_MESSAGE, static_cast<nk_handle>(handle), value.c_str(),
                  json ? NK_OK : NK_ERROR_UNKNOWN);
    });
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnNavigated(JNIEnv *env, jclass,
                                                                           jlong handle,
                                                                           jstring url,
                                                                           jstring title) {
    nk::core::callback_boundary([&] {
        if (!webview(static_cast<nk_handle>(handle)))
            return;
        const auto url_value = to_utf8(env, url);
        emit_text(NK_EVENT_WEBVIEW_NAVIGATED, static_cast<nk_handle>(handle), url_value.c_str());
        const auto title_value = to_utf8(env, title);
        emit_text(NK_EVENT_WEBVIEW_TITLE_CHANGED, static_cast<nk_handle>(handle),
                  title_value.c_str());
    });
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnEvaluation(
    JNIEnv *env, jclass, jlong handle, jlong request, jstring result, jstring error) {
    nk::core::callback_boundary([&] {
        const auto found = evaluations.find(static_cast<nk_request_id>(request));
        if (found == evaluations.end() || found->second != static_cast<nk_handle>(handle))
            return;
        evaluations.erase(found);
        jstring text = error ? error : result;
        const auto value = to_utf8(env, text);
        emit_text(NK_EVENT_WEBVIEW_EVAL_COMPLETE, static_cast<nk_handle>(handle), value.c_str(),
                  error ? NK_ERROR_UNKNOWN : NK_OK, static_cast<nk_request_id>(request));
    });
}

JNIEXPORT jboolean JNICALL Java_io_nativekit_NativeKitBridge_nativeOnNavigationRequest(
    JNIEnv *env, jclass, jlong handle, jstring url) {
    bool retained = false;
    nk::core::callback_boundary([&] {
        auto resource = webview(static_cast<nk_handle>(handle));
        if (!resource || !resource->navigation_policy)
            return;
        const auto value = to_utf8(env, url);
        const auto request = nk::core::next_request_id();
        navigation_decisions.emplace(request,
                                     NavigationDecision{static_cast<nk_handle>(handle), value});
        nk::core::QueuedEvent event;
        event.kind = NK_EVENT_WEBVIEW_NAVIGATION_REQUEST;
        event.source = static_cast<nk_handle>(handle);
        event.request_id = request;
        event.data = bytes(value.c_str());
        if (nk::core::push_event(std::move(event)) != NK_OK)
            navigation_decisions.erase(request);
        else
            retained = true;
    });
    return retained ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnNavigationFailed(
    JNIEnv *env, jclass, jlong handle, jint category, jstring message) {
    nk::core::callback_boundary([&] {
        if (!webview(static_cast<nk_handle>(handle)))
            return;
        const auto stable_category =
            category >= NK_NAVIGATION_ERROR_OTHER && category <= NK_NAVIGATION_ERROR_CANCELLED
                ? static_cast<uint32_t>(category)
                : static_cast<uint32_t>(NK_NAVIGATION_ERROR_OTHER);
        const auto value = to_utf8(env, message);
        emit_text(NK_EVENT_WEBVIEW_NAVIGATION_FAILED, static_cast<nk_handle>(handle), value.c_str(),
                  NK_ERROR_UNKNOWN, NK_INVALID_REQUEST_ID, stable_category);
    });
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnRenderProcessGone(
    JNIEnv *, jclass, jlong handle, jboolean crashed) {
    nk::core::callback_boundary([&] {
        const auto source = static_cast<nk_handle>(handle);
        if (!abandon_webview(source))
            return;
        emit_text(NK_EVENT_WEBVIEW_PROCESS_TERMINATED, source, nullptr, NK_ERROR_UNKNOWN,
                  NK_INVALID_REQUEST_ID, crashed ? 1u : 0u);
    });
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnFileDialog(
    JNIEnv *env, jclass, jlong request, jboolean accepted, jobjectArray values,
    jobjectArray mime_types, jobjectArray display_names, jintArray resource_flags) {
    nk::core::callback_boundary([&] {
        const auto request_id = static_cast<nk_request_id>(request);
        const auto found = file_dialogs.find(request_id);
        if (found == file_dialogs.end())
            return;
        const auto dialog = found->second;
        file_dialogs.erase(found);
        std::vector<std::string> uris;
        const auto count = values ? env->GetArrayLength(values) : 0;
        uris.reserve(static_cast<std::size_t>(count));
        for (jsize index = 0; index < count; ++index) {
            auto value = static_cast<jstring>(env->GetObjectArrayElement(values, index));
            uris.push_back(to_utf8(env, value));
            if (value)
                env->DeleteLocalRef(value);
        }
        nk::core::QueuedEvent event;
        event.kind = NK_EVENT_DIALOG_RESOURCES_COMPLETE;
        event.flags = dialog.operation;
        event.request_id = request_id;
        std::vector<ResourceValue> resources;
        resources.reserve(uris.size());
        jint *flags = resource_flags ? env->GetIntArrayElements(resource_flags, nullptr) : nullptr;
        const auto flag_count = resource_flags ? env->GetArrayLength(resource_flags) : 0;
        const auto mime_count = mime_types ? env->GetArrayLength(mime_types) : 0;
        const auto name_count = display_names ? env->GetArrayLength(display_names) : 0;
        for (std::size_t index = 0; index < uris.size(); ++index) {
            ResourceValue resource;
            resource.uri = std::move(uris[index]);
            auto mime = index < static_cast<std::size_t>(mime_count)
                            ? static_cast<jstring>(
                                  env->GetObjectArrayElement(mime_types, static_cast<jsize>(index)))
                            : nullptr;
            auto name = index < static_cast<std::size_t>(name_count)
                            ? static_cast<jstring>(env->GetObjectArrayElement(
                                  display_names, static_cast<jsize>(index)))
                            : nullptr;
            resource.mime_type = to_utf8(env, mime);
            resource.display_name = to_utf8(env, name);
            if (flags && index < static_cast<std::size_t>(flag_count))
                resource.flags = static_cast<uint32_t>(flags[index]);
            resources.push_back(std::move(resource));
            if (name)
                env->DeleteLocalRef(name);
            if (mime)
                env->DeleteLocalRef(mime);
        }
        if (flags)
            env->ReleaseIntArrayElements(resource_flags, flags, JNI_ABORT);
        event.data = resource_payload(accepted == JNI_TRUE, resources);
        nk::core::push_event(std::move(event));
    });
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnIncomingIntent(
    JNIEnv *env, jclass, jlong host_handle, jint kind, jstring text, jstring subject,
    jobjectArray uris, jobjectArray mime_types, jobjectArray display_names,
    jintArray resource_flags) {
    nk::core::callback_boundary([&] {
        const auto source = static_cast<nk_handle>(host_handle);
        if (!host(source) || (kind != 1 && kind != 2))
            return;
        const auto count = uris ? env->GetArrayLength(uris) : 0;
        const auto mime_count = mime_types ? env->GetArrayLength(mime_types) : 0;
        const auto name_count = display_names ? env->GetArrayLength(display_names) : 0;
        const auto flag_count = resource_flags ? env->GetArrayLength(resource_flags) : 0;
        jint *flags = resource_flags ? env->GetIntArrayElements(resource_flags, nullptr) : nullptr;
        std::vector<ResourceValue> resources;
        resources.reserve(static_cast<std::size_t>(count));
        for (jsize index = 0; index < count; ++index) {
            auto uri = static_cast<jstring>(env->GetObjectArrayElement(uris, index));
            auto mime = index < mime_count
                            ? static_cast<jstring>(env->GetObjectArrayElement(mime_types, index))
                            : nullptr;
            auto name = index < name_count
                            ? static_cast<jstring>(env->GetObjectArrayElement(display_names, index))
                            : nullptr;
            ResourceValue resource;
            resource.uri = to_utf8(env, uri);
            resource.mime_type = to_utf8(env, mime);
            resource.display_name = to_utf8(env, name);
            if (flags && index < flag_count)
                resource.flags = static_cast<uint32_t>(flags[index]);
            if (!resource.uri.empty())
                resources.push_back(std::move(resource));
            if (mime)
                env->DeleteLocalRef(mime);
            if (name)
                env->DeleteLocalRef(name);
            if (uri)
                env->DeleteLocalRef(uri);
        }
        if (flags)
            env->ReleaseIntArrayElements(resource_flags, flags, JNI_ABORT);
        nk::core::QueuedEvent event;
        event.kind = kind == 1 ? NK_EVENT_RESOURCE_OPENED : NK_EVENT_SHARE_RECEIVED;
        event.source = source;
        if (kind == 1) {
            if (resources.empty())
                return;
            event.data = resource_payload(false, resources);
        } else {
            const auto text_value = to_utf8(env, text);
            const auto subject_value = to_utf8(env, subject);
            event.data = received_share_payload(text_value, subject_value, resources);
        }
        nk::core::push_event(std::move(event));
    });
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnResourceDrop(
    JNIEnv *env, jclass, jlong host_handle, jfloat x, jfloat y, jstring text, jobjectArray uris,
    jobjectArray mime_types, jobjectArray display_names, jintArray resource_flags) {
    nk::core::callback_boundary([&] {
        const auto source = static_cast<nk_handle>(host_handle);
        if (!host(source))
            return;
        const auto count = uris ? env->GetArrayLength(uris) : 0;
        const auto mime_count = mime_types ? env->GetArrayLength(mime_types) : 0;
        const auto name_count = display_names ? env->GetArrayLength(display_names) : 0;
        const auto flag_count = resource_flags ? env->GetArrayLength(resource_flags) : 0;
        jint *flags = resource_flags ? env->GetIntArrayElements(resource_flags, nullptr) : nullptr;
        std::vector<ResourceValue> resources;
        resources.reserve(static_cast<std::size_t>(count));
        for (jsize index = 0; index < count; ++index) {
            auto uri = static_cast<jstring>(env->GetObjectArrayElement(uris, index));
            auto mime = index < mime_count
                            ? static_cast<jstring>(env->GetObjectArrayElement(mime_types, index))
                            : nullptr;
            auto name = index < name_count
                            ? static_cast<jstring>(env->GetObjectArrayElement(display_names, index))
                            : nullptr;
            ResourceValue resource;
            resource.uri = to_utf8(env, uri);
            resource.mime_type = to_utf8(env, mime);
            resource.display_name = to_utf8(env, name);
            if (flags && index < flag_count)
                resource.flags = static_cast<uint32_t>(flags[index]);
            if (!resource.uri.empty())
                resources.push_back(std::move(resource));
            if (name)
                env->DeleteLocalRef(name);
            if (mime)
                env->DeleteLocalRef(mime);
            if (uri)
                env->DeleteLocalRef(uri);
        }
        if (flags)
            env->ReleaseIntArrayElements(resource_flags, flags, JNI_ABORT);
        const auto text_value = to_utf8(env, text);
        if (resources.empty() && text_value.empty())
            return;
        nk::core::QueuedEvent event;
        event.kind = NK_EVENT_RESOURCE_DROP;
        event.source = source;
        event.data = resource_drop_payload(x, y, text_value, resources);
        nk::core::push_event(std::move(event));
    });
}

JNIEXPORT void JNICALL
Java_io_nativekit_NativeKitBridge_nativeOnNotificationDelivered(JNIEnv *, jclass, jlong request) {
    nk::core::callback_boundary([&] {
        const auto request_id = static_cast<nk_request_id>(request);
        const auto found = notifications.find(request_id);
        if (found == notifications.end())
            return;
        found->second = true;
        emit_text(NK_EVENT_NOTIFICATION_DELIVERED, NK_INVALID_HANDLE, nullptr, NK_OK, request_id);
    });
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnNotificationFailed(
    JNIEnv *env, jclass, jlong request, jstring message) {
    nk::core::callback_boundary([&] {
        const auto request_id = static_cast<nk_request_id>(request);
        if (notifications.erase(request_id) == 0)
            return;
        const auto text = to_utf8(env, message);
        emit_text(NK_EVENT_NOTIFICATION_FAILED, NK_INVALID_HANDLE, text.c_str(), NK_ERROR_UNKNOWN,
                  request_id);
    });
}

JNIEXPORT void JNICALL
Java_io_nativekit_NativeKitBridge_nativeOnNotificationActivated(JNIEnv *, jclass, jlong request) {
    nk::core::callback_boundary([&] {
        const auto request_id = static_cast<nk_request_id>(request);
        if (notifications.find(request_id) == notifications.end())
            return;
        emit_text(NK_EVENT_NOTIFICATION_ACTIVATED, NK_INVALID_HANDLE, nullptr, NK_OK, request_id);
    });
}

JNIEXPORT void JNICALL
Java_io_nativekit_NativeKitBridge_nativeOnNotificationDismissed(JNIEnv *, jclass, jlong request) {
    nk::core::callback_boundary([&] {
        const auto request_id = static_cast<nk_request_id>(request);
        if (notifications.erase(request_id) == 0)
            return;
        emit_text(NK_EVENT_NOTIFICATION_DISMISSED, NK_INVALID_HANDLE, nullptr, NK_OK, request_id);
    });
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnGeometry(
    JNIEnv *, jclass, jlong handle, jint width, jint height, jfloat scale, jint inset_left,
    jint inset_top, jint inset_right, jint inset_bottom, jint keyboard_bottom) {
    nk::core::callback_boundary([&] {
        if (!host(static_cast<nk_handle>(handle)))
            return;
        const nk_mobile_host_geometry geometry{sizeof(nk_mobile_host_geometry),
                                               width,
                                               height,
                                               scale,
                                               inset_left,
                                               inset_top,
                                               inset_right,
                                               inset_bottom,
                                               keyboard_bottom,
                                               {0, 0}};
        nk::core::QueuedEvent event;
        event.kind = NK_EVENT_MOBILE_HOST_GEOMETRY_CHANGED;
        event.source = static_cast<nk_handle>(handle);
        event.data = bytes_of(geometry);
        nk::core::push_event(std::move(event));
    });
}

JNIEXPORT void JNICALL Java_io_nativekit_NativeKitBridge_nativeOnOrientation(JNIEnv *, jclass,
                                                                             jlong handle,
                                                                             jint device,
                                                                             jint display) {
    nk::core::callback_boundary([&] {
        if (!host(static_cast<nk_handle>(handle)))
            return;
        if (device != static_cast<jint>(NK_ORIENTATION_UNKNOWN) &&
            static_cast<nk_orientation>(device) != last_device_orientation) {
            last_device_orientation = static_cast<nk_orientation>(device);
            const nk_orientation_event payload{
                sizeof(nk_orientation_event), static_cast<nk_orientation>(device), 0, {0, 0}};
            nk::core::QueuedEvent event;
            event.kind = NK_EVENT_DEVICE_ORIENTATION_CHANGED;
            event.source = NK_INVALID_HANDLE;
            event.data = bytes_of(payload);
            nk::core::push_event(std::move(event));
        }
        auto display_state = display_orientations.find(static_cast<nk_handle>(handle));
        if (display != static_cast<jint>(NK_ORIENTATION_UNKNOWN) &&
            display_state != display_orientations.end() &&
            static_cast<nk_orientation>(display) != display_state->second) {
            display_state->second = static_cast<nk_orientation>(display);
            const nk_orientation_event payload{
                sizeof(nk_orientation_event), static_cast<nk_orientation>(display), 0, {0, 0}};
            nk::core::QueuedEvent event;
            event.kind = NK_EVENT_DISPLAY_ORIENTATION_CHANGED;
            event.source = static_cast<nk_handle>(handle);
            event.data = bytes_of(payload);
            nk::core::push_event(std::move(event));
        }
    });
}

} // extern "C"
