#include "web/web_internal.h"
#include "nativekit_dialog.h"
#include "core/resource_events.hpp"
#include <mutex>
#include <string_view>
#include <unordered_map>

namespace nk::web_backend {

struct WebResourceStream final : nk::core::Resource {
    std::mutex mutex;
    std::string uri;
    std::vector<std::byte> data;
    uint64_t position = 0;
    uint32_t flags = 0;
    bool commit_started = false;
};

struct PendingWebResourceWrite {
    std::string uri;
    std::vector<std::byte> data;
};

struct PendingWebResourceDialog {
    nk_dialog_operation operation = NK_DIALOG_OPEN_RESOURCE;
    nk_handle parent = NK_INVALID_HANDLE;
};

static std::unordered_map<nk_request_id, PendingWebResourceDialog> pending_resource_dialogs;

static std::mutex pending_resource_writes_mutex;
static std::vector<PendingWebResourceWrite> pending_resource_writes;

nk_result resource_error(nk_result result, const char *message) {
    nk::core::clear_error();
    nk::core::set_error(message);
    return result;
}

static std::shared_ptr<WebResourceStream> get_resource_stream(nk_handle handle) {
    return get_resource<WebResourceStream>(handle, nk::core::ResourceType::resource_stream,
                                           "invalid web resource stream handle");
}

constexpr std::string_view web_file_handle_uri_prefix = "nativekit-file-handle://";
constexpr std::string_view web_download_uri_prefix = "nativekit-download://";

static bool is_web_file_handle_uri(const char *uri) {
    return uri && std::string_view(uri).compare(0, web_file_handle_uri_prefix.size(),
                                                web_file_handle_uri_prefix) == 0;
}

static bool is_web_download_uri(const char *uri) {
    return uri && std::string_view(uri).compare(0, web_download_uri_prefix.size(),
                                                web_download_uri_prefix) == 0;
}

void flush_web_resource_writes() noexcept {
    std::vector<PendingWebResourceWrite> writes;
    {
        std::lock_guard lock(pending_resource_writes_mutex);
        writes.swap(pending_resource_writes);
    }
    for (const auto &write : writes) {
        if (write.data.size() > std::numeric_limits<uint32_t>::max())
            continue;
        nk::web::write_resource(write.uri.c_str(), write.data.data(),
                                static_cast<uint32_t>(write.data.size()));
    }
}

static bool valid_resource_dialog_options(const nk_file_dialog_options *options) {
    if (!options || options->struct_size < sizeof(*options) ||
        (options->flags &
         ~(NK_DIALOG_ALLOW_MULTIPLE | NK_DIALOG_CONFIRM_OVERWRITE | NK_DIALOG_SHOW_HIDDEN)) ||
        (options->filter_count && !options->filters) || !nk::platform::valid_utf8(options->title) ||
        !nk::platform::valid_utf8(options->initial_path) ||
        !nk::platform::valid_utf8(options->suggested_name))
        return false;
    for (uint32_t index = 0; index < options->filter_count; ++index) {
        const auto &filter = options->filters[index];
        if (!filter.patterns || !*filter.patterns || !nk::platform::valid_utf8(filter.name) ||
            !nk::platform::valid_utf8(filter.patterns))
            return false;
    }
    return true;
}

static std::string resource_dialog_accept(const nk_file_dialog_options *options) {
    std::string result;
    for (uint32_t index = 0; index < options->filter_count; ++index) {
        if (!result.empty())
            result += ';';
        result += options->filters[index].patterns;
    }
    return result;
}

void on_resource_dialog(const nk::web::ResourceDialogEvent &event, void *user_data) {
    nk::core::callback_boundary([&] {
        auto *window = static_cast<WebWindowResource *>(user_data);
        if (!window || !nk::core::is_runtime_generation(window->generation) ||
            pending_resource_dialogs.erase(event.request) == 0)
            return;
        const auto flags = event.kind == NK_DIALOG_OPEN_RESOURCE ? NK_RESOURCE_READABLE
                           : event.kind == NK_DIALOG_SAVE_RESOURCE
                               ? NK_RESOURCE_WRITABLE
                               : NK_RESOURCE_READABLE | NK_RESOURCE_WRITABLE;
        const auto resources = event.result == NK_OK && event.accepted && event.uris
                                   ? nk::platform::resources_from_uri_list(event.uris, flags)
                                   : std::vector<nk::platform::ResourceValue>{};
        nk::core::QueuedEvent queued;
        queued.kind = NK_EVENT_DIALOG_RESOURCES_COMPLETE;
        queued.source = window->handle;
        queued.request_id = event.request;
        queued.flags = event.kind;
        queued.result = event.result;
        queued.data_count = static_cast<uint32_t>(resources.size());
        queued.data = nk::platform::resource_payload(event.accepted, resources);
        nk::core::push_event(std::move(queued));
    });
}

void reset_resources() {
    pending_resource_dialogs.clear();
}

} // namespace nk::web_backend

using namespace nk::web_backend;

extern "C" {

nk_result start_web_resource_dialog(nk_dialog_operation operation, nk_handle parent,
                                    const nk_file_dialog_options *options,
                                    nk_request_id *out_request) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!out_request || !valid_resource_dialog_options(options))
        return invalid_argument("invalid web resource dialog options");
    auto window = parent == NK_INVALID_HANDLE ? first_window() : get_window(parent);
    if (!window)
        return invalid_handle("invalid web dialog parent");
    *out_request = NK_INVALID_REQUEST_ID;
    const auto request = nk::core::next_request_id();
    pending_resource_dialogs.emplace(request, PendingWebResourceDialog{operation, window->handle});
    const bool multiple =
        operation == NK_DIALOG_OPEN_RESOURCE && (options->flags & NK_DIALOG_ALLOW_MULTIPLE) != 0;
    const auto accept = resource_dialog_accept(options);
    if (!nk::web::pick_resources(window->selector.c_str(), window->handle, request, operation,
                                 multiple, options->title ? options->title : "", accept.c_str(),
                                 options->suggested_name ? options->suggested_name : "")) {
        pending_resource_dialogs.erase(request);
        return unsupported("browser resource picker is unavailable");
    }
    *out_request = request;
    return NK_OK;
}

nk_result NK_CALL nk_dialog_open_resource(nk_handle parent, const nk_file_dialog_options *options,
                                          nk_request_id *out_request) {
    return start_web_resource_dialog(NK_DIALOG_OPEN_RESOURCE, parent, options, out_request);
}

nk_result NK_CALL nk_dialog_save_resource(nk_handle parent, const nk_file_dialog_options *options,
                                          nk_request_id *out_request) {
    return start_web_resource_dialog(NK_DIALOG_SAVE_RESOURCE, parent, options, out_request);
}

nk_result NK_CALL nk_dialog_select_resource_directory(nk_handle parent,
                                                      const nk_file_dialog_options *options,
                                                      nk_request_id *out_request) {
    return start_web_resource_dialog(NK_DIALOG_SELECT_RESOURCE_DIRECTORY, parent, options,
                                     out_request);
}

nk_result NK_CALL nk_dialog_cancel(nk_request_id request) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    const auto found = pending_resource_dialogs.find(request);
    if (!request || found == pending_resource_dialogs.end()) {
        nk::core::set_error("invalid or completed web resource dialog request");
        return NK_ERROR_INVALID_REQUEST;
    }
    const auto dialog = found->second;
    pending_resource_dialogs.erase(found);
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_DIALOG_RESOURCES_COMPLETE;
    event.source = dialog.parent;
    event.flags = dialog.operation;
    event.request_id = request;
    event.data = nk::platform::resource_payload(false, {});
    return nk::core::push_event(std::move(event));
}

nk_result NK_CALL nk_resource_set_persisted_access(const nk_resource *resource,
                                                   uint32_t access_flags, uint32_t *out_flags) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!resource || resource->struct_size < sizeof(nk_resource) || !resource->uri ||
        !*resource->uri || !out_flags ||
        (access_flags & ~(NK_RESOURCE_READABLE | NK_RESOURCE_WRITABLE)) != 0)
        return invalid_argument("web persisted resource access arguments are invalid");
    *out_flags = 0;
    return unsupported("browser resource permissions are runtime-scoped");
}

nk_result NK_CALL nk_resource_get_persisted_access(const nk_resource *resource,
                                                   uint32_t *out_flags) {
    if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
        return result;
    if (!resource || resource->struct_size < sizeof(nk_resource) || !resource->uri ||
        !*resource->uri || !out_flags)
        return invalid_argument("web persisted resource access arguments are invalid");
    *out_flags = 0;
    return unsupported("browser resource permissions are runtime-scoped");
}

nk_result NK_CALL nk_resource_open(const nk_resource *resource, uint32_t flags,
                                   nk_handle *out_stream) {
    return nk::core::result_boundary(
        "unexpected error while opening web resource", [&]() -> nk_result {
            if (const auto result = nk::core::require_ui_thread(); result != NK_OK)
                return result;
            if (!resource || resource->struct_size < sizeof(nk_resource) || !resource->uri ||
                !*resource->uri || !out_stream ||
                (flags & (NK_RESOURCE_OPEN_READ | NK_RESOURCE_OPEN_WRITE)) == 0 ||
                (flags & ~(NK_RESOURCE_OPEN_READ | NK_RESOURCE_OPEN_WRITE |
                           NK_RESOURCE_OPEN_CREATE | NK_RESOURCE_OPEN_TRUNCATE)) != 0 ||
                ((flags & (NK_RESOURCE_OPEN_CREATE | NK_RESOURCE_OPEN_TRUNCATE)) != 0 &&
                 (flags & NK_RESOURCE_OPEN_WRITE) == 0))
                return invalid_argument("web resource open arguments are invalid");
            *out_stream = NK_INVALID_HANDLE;
            if ((flags & NK_RESOURCE_OPEN_READ) != 0)
                return unsupported("browser resource reads use nk_resource_load_async");
            if (!is_web_file_handle_uri(resource->uri) && !is_web_download_uri(resource->uri))
                return unsupported("web resource streams require a retained file handle");
            if (is_web_file_handle_uri(resource->uri) &&
                !nk::web::has_resource_handle(resource->uri))
                return unsupported("browser file handle is no longer available");

            auto resource_stream = std::make_shared<WebResourceStream>();
            resource_stream->uri = resource->uri;
            resource_stream->flags = NK_RESOURCE_STREAM_WRITABLE | NK_RESOURCE_STREAM_SEEKABLE |
                                     NK_RESOURCE_STREAM_SIZE_KNOWN;
            const auto handle = nk::core::handles().insert(nk::core::ResourceType::resource_stream,
                                                           resource_stream);
            if (handle == NK_INVALID_HANDLE)
                return resource_error(NK_ERROR_OUT_OF_MEMORY,
                                      "could not allocate web resource stream handle");
            *out_stream = handle;
            return NK_OK;
        });
}

nk_result NK_CALL nk_resource_stream_info_get(nk_handle handle, nk_resource_stream_info *out_info) {
    if (!out_info || out_info->struct_size < sizeof(nk_resource_stream_info))
        return resource_error(NK_ERROR_INVALID_ARGUMENT, "web resource stream info is invalid");
    auto resource = get_resource_stream(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    const auto struct_size = out_info->struct_size;
    std::lock_guard lock(resource->mutex);
    *out_info = {};
    out_info->struct_size = struct_size;
    out_info->flags = resource->flags;
    out_info->size = resource->data.size();
    return NK_OK;
}

nk_result NK_CALL nk_resource_read(nk_handle handle, void *buffer, uint64_t size,
                                   uint64_t *out_read) {
    if ((!buffer && size) || !out_read)
        return resource_error(NK_ERROR_INVALID_ARGUMENT, "web resource read arguments are invalid");
    auto resource = get_resource_stream(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    std::lock_guard lock(resource->mutex);
    if (!(resource->flags & NK_RESOURCE_STREAM_READABLE))
        return resource_error(NK_ERROR_UNSUPPORTED, "web resource stream is not readable");
    *out_read = 0;
    if (resource->position >= resource->data.size())
        return NK_OK;
    const auto available = static_cast<uint64_t>(resource->data.size()) - resource->position;
    const auto count = std::min(size, available);
    if (count != 0)
        std::memcpy(buffer, resource->data.data() + static_cast<std::size_t>(resource->position),
                    static_cast<std::size_t>(count));
    resource->position += count;
    *out_read = count;
    return NK_OK;
}

nk_result NK_CALL nk_resource_write(nk_handle handle, const void *buffer, uint64_t size,
                                    uint64_t *out_written) {
    return nk::core::result_boundary(
        "unexpected error while writing web resource", [&]() -> nk_result {
            if ((!buffer && size) || !out_written)
                return resource_error(NK_ERROR_INVALID_ARGUMENT,
                                      "web resource write arguments are invalid");
            auto resource = get_resource_stream(handle);
            if (!resource)
                return NK_ERROR_INVALID_HANDLE;
            std::lock_guard lock(resource->mutex);
            if (!(resource->flags & NK_RESOURCE_STREAM_WRITABLE))
                return resource_error(NK_ERROR_UNSUPPORTED, "web resource stream is not writable");
            if (size > std::numeric_limits<uint64_t>::max() - resource->position)
                return resource_error(NK_ERROR_INVALID_ARGUMENT, "web resource write is too large");
            const auto end = resource->position + size;
            if (end > std::numeric_limits<std::size_t>::max())
                return resource_error(NK_ERROR_INVALID_ARGUMENT, "web resource write is too large");
            if (end > resource->data.size())
                resource->data.resize(static_cast<std::size_t>(end));
            if (size != 0)
                std::memcpy(resource->data.data() + static_cast<std::size_t>(resource->position),
                            buffer, static_cast<std::size_t>(size));
            resource->position = end;
            *out_written = size;
            return NK_OK;
        });
}

nk_result NK_CALL nk_resource_seek(nk_handle handle, int64_t offset, nk_seek_origin origin,
                                   uint64_t *out_position) {
    if (!out_position || origin > NK_SEEK_END)
        return resource_error(NK_ERROR_INVALID_ARGUMENT, "web resource seek arguments are invalid");
    auto resource = get_resource_stream(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    std::lock_guard lock(resource->mutex);
    if (!(resource->flags & NK_RESOURCE_STREAM_SEEKABLE))
        return resource_error(NK_ERROR_UNSUPPORTED, "web resource stream is not seekable");
    const auto base = origin == NK_SEEK_START     ? uint64_t{0}
                      : origin == NK_SEEK_CURRENT ? resource->position
                                                  : static_cast<uint64_t>(resource->data.size());
    uint64_t position = 0;
    if (offset >= 0) {
        const auto distance = static_cast<uint64_t>(offset);
        if (distance > std::numeric_limits<uint64_t>::max() - base)
            return resource_error(NK_ERROR_UNKNOWN, "web resource seek failed");
        position = base + distance;
    } else {
        const auto distance = static_cast<uint64_t>(-(offset + 1)) + 1;
        if (distance > base)
            return resource_error(NK_ERROR_UNKNOWN, "web resource seek failed");
        position = base - distance;
    }
    if (position > std::numeric_limits<std::size_t>::max())
        return resource_error(NK_ERROR_UNKNOWN, "web resource seek failed");
    resource->position = position;
    *out_position = position;
    return NK_OK;
}

nk_result NK_CALL nk_resource_close(nk_handle handle) {
    return nk::core::result_boundary(
        "unexpected error while closing web resource", [&]() -> nk_result {
            auto resource = get_resource_stream(handle);
            if (!resource)
                return NK_ERROR_INVALID_HANDLE;
            PendingWebResourceWrite write;
            {
                std::lock_guard lock(resource->mutex);
                if ((resource->flags & NK_RESOURCE_STREAM_WRITABLE) && !resource->commit_started) {
                    write.uri = resource->uri;
                    write.data = resource->data;
                }
            }
            if (write.uri.size() != 0) {
                std::lock_guard lock(pending_resource_writes_mutex);
                pending_resource_writes.push_back(std::move(write));
            }
            if (!nk::core::handles().erase(handle, nk::core::ResourceType::resource_stream))
                return resource_error(NK_ERROR_INVALID_HANDLE,
                                      "invalid web resource stream handle");
            return NK_OK;
        });
}

EMSCRIPTEN_KEEPALIVE void nk_web_host_resource_commit_complete(double request_value,
                                                               nk_result result, uint32_t flags) {
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_RESOURCE_COMMIT_COMPLETE;
    event.request_id = static_cast<nk_request_id>(request_value);
    event.result = result;
    event.flags = flags;
    (void)nk::core::push_event(std::move(event));
}

nk_result NK_CALL nk_resource_commit(nk_handle handle, nk_request_id *out_request) {
    if (!out_request)
        return resource_error(NK_ERROR_INVALID_ARGUMENT, "resource commit output is null");
    auto resource = get_resource_stream(handle);
    if (!resource)
        return NK_ERROR_INVALID_HANDLE;
    std::string uri;
    std::vector<std::byte> data;
    {
        std::lock_guard lock(resource->mutex);
        if (!(resource->flags & NK_RESOURCE_STREAM_WRITABLE))
            return resource_error(NK_ERROR_UNSUPPORTED, "web resource stream is not writable");
        uri = resource->uri;
        data = resource->data;
        resource->commit_started = true;
    }
    if (data.size() > std::numeric_limits<uint32_t>::max())
        return resource_error(NK_ERROR_PAYLOAD_TOO_LARGE, "web resource commit is too large");
    const auto request = nk::core::next_request_id();
    if (!nk::web::commit_resource(uri.c_str(), data.data(), static_cast<uint32_t>(data.size()),
                                  request)) {
        {
            std::lock_guard lock(resource->mutex);
            resource->commit_started = false;
        }
        return resource_error(NK_ERROR_UNSUPPORTED, "browser file commit is unavailable");
    }
    *out_request = request;
    return NK_OK;
}

} // extern "C"
