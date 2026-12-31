#include "web/host_internal.h"

#include "core/event_queue.hpp"
#include "core/resource_events.hpp"
#include "core/runtime.hpp"
#include "nativekit_system.h"

#include <emscripten/emscripten.h>

#include <utility>

// clang-format off
EM_JS(int, nk_web_share, (const char *title, const char *text, const char *uris), {
    if (!navigator.share)
        return 0;
    const titleValue = UTF8ToString(title);
    const textValue = UTF8ToString(text);
    const uriLines = UTF8ToString(uris).split(String.fromCharCode(10)).filter(value => value.length);
    const data = {title: titleValue};
    if (textValue)
        data.text = textValue;
    if (uriLines.length === 1 && !textValue)
        data.url = uriLines[0];
    else if (uriLines.length)
        data.text = (data.text ? data.text + "\n" : "") + uriLines.join("\n");
    try {
        navigator.share(data).catch(() => {});
        return 1;
    } catch (error) {
        return 0;
    }
});

EM_JS(void, nk_web_pick_resources,
      (const char *selector, int route, double request, int kind, int multiple, const char *title,
       const char *accept, const char *suggested_name, int result_ok, int result_unsupported,
       int result_unknown, int open_resource, int save_resource, int select_resource_directory), {
          const complete = (result, accepted, uris) => {
              ccall("nk_web_host_resource_dialog_complete", null,
                    ["number", "number", "number", "number", "number", "string"],
                    [route, request, kind, result, accepted ? 1 : 0, uris || ""]);
          };
          const titleValue = title ? UTF8ToString(title) : "";
          const acceptValue = accept ? UTF8ToString(accept) : "";
          const suggestedValue = suggested_name ? UTF8ToString(suggested_name) : "";
          const patterns = acceptValue.split(";").map(value => value.trim()).filter(Boolean);
          const pickerTypes = () => {
              if (!patterns.length)
                  return undefined;
              const extensions = patterns.filter(value => value.startsWith("*."))
                  .map(value => value.slice(1));
              const mimeTypes = patterns.filter(value => value.includes("/"));
              const accepted = {};
              if (mimeTypes.length)
                  for (const mime of mimeTypes)
                      accepted[mime] = extensions;
              else if (extensions.length)
                  accepted["application/octet-stream"] = extensions;
              return Object.keys(accepted).length
                  ? [{description: titleValue || "Files", accept: accepted}]
                  : undefined;
          };
          const release = file => {
              const uri = URL.createObjectURL(file);
              const canvas = document.querySelector(UTF8ToString(selector));
              if (canvas) {
                  canvas._nkResourceUrls = canvas._nkResourceUrls || [];
                  canvas._nkResourceUrls.push(uri);
              }
              return uri;
          };
          const retainHandle = (handle, uri) => {
              Module._nkNativeKitResourceHandles = Module._nkNativeKitResourceHandles || {};
              Module._nkNativeKitResourceHandles[uri] = handle;
              const canvas = document.querySelector(UTF8ToString(selector));
              if (canvas) {
                  canvas._nkResourceHandleUris = canvas._nkResourceHandleUris || [];
                  canvas._nkResourceHandleUris.push(uri);
              }
              return uri;
          };
          // Each URI is followed by a tab and the file's name, which blob: and handle URIs do not carry.
          const named = (uri, name) => !name ? uri :
              uri + "\t" + String(name).split("\t").join(" ").split("\r").join(" ").split("\n").join(" ");
          const completeFiles = files => {
              const uris = Array.from(files || []).map(file => named(release(file), file.name));
              complete(result_ok, uris.length > 0, uris.join("\r\n"));
          };
          const openWithInput = (directory) => {
              const input = document.createElement("input");
              let completed = false;
              const onFocus = () => window.setTimeout(() => finish(null, false), 100);
              const finish = (files, accepted) => {
                  if (completed)
                      return;
                  completed = true;
                  window.removeEventListener("focus", onFocus);
                  if (accepted)
                      completeFiles(files);
                  else
                      complete(result_ok, false, "");
                  input.remove();
              };
              input.type = "file";
              input.multiple = !!multiple || !!directory;
              input.accept = acceptValue;
              if (directory) {
                  input.setAttribute("webkitdirectory", "");
                  input.setAttribute("directory", "");
              }
              input.style.display = "none";
              input.addEventListener("change", () => {
                  finish(input.files, input.files && input.files.length > 0);
              }, {once: true});
              input.addEventListener("cancel", () => finish(null, false), {once: true});
              document.body.appendChild(input);
              window.addEventListener("focus", onFocus, {once: true});
              input.click();
          };
          const openWithFileSystemAccess = async () => {
              try {
                  if (kind === select_resource_directory && window.showDirectoryPicker) {
                      const handle = await window.showDirectoryPicker({mode: "readwrite"});
                      const uri = retainHandle(handle, "nativekit-directory-handle://" + request);
                      complete(result_ok, true, named(uri, handle.name));
                      return;
                  }
                  if (kind === save_resource && window.showSaveFilePicker) {
                      const handle = await window.showSaveFilePicker({
                          suggestedName: suggestedValue || "untitled",
                          types: pickerTypes() || []
                      });
                      const uri = retainHandle(handle, "nativekit-file-handle://" + request);
                      complete(result_ok, true, named(uri, handle.name));
                      return;
                  }
                  if (kind === open_resource && window.showOpenFilePicker) {
                      const handles = await window.showOpenFilePicker({
                          multiple: !!multiple,
                          types: pickerTypes() || []
                      });
                      const files = [];
                      for (const handle of handles)
                          files.push(await handle.getFile());
                      completeFiles(files);
                      return;
                  }
                  if (kind === open_resource || kind === select_resource_directory) {
                      openWithInput(kind === select_resource_directory);
                      return;
                  }
                  if (kind === save_resource) {
                      const name = encodeURIComponent(suggestedValue || "untitled");
                      complete(result_ok, true,
                               named("nativekit-download://" + request + "/" + name, suggestedValue || "untitled"));
                      return;
                  }
                  complete(result_unsupported, false, "");
              } catch (error) {
                  if (error && error.name === "AbortError")
                      complete(result_ok, false, "");
                  else
                      complete(result_unknown, false, "");
              }
          };
          openWithFileSystemAccess();
      });

EM_JS(void, nk_web_fetch_resource, (const char *uri, double request), {
    const requests = Module.nativekitResourceFetches ||
        (Module.nativekitResourceFetches = Object.create(null));
    const key = String(request);
    const controller = typeof AbortController === "function" ? new AbortController() : null;
    if (controller)
        requests[key] = controller;
    let completed = false;
    const complete = (result, pointer, size) => {
        if (completed) {
            if (pointer)
                _free(pointer);
            return;
        }
        completed = true;
        if (controller && requests[key] === controller)
            delete requests[key];
        ccall("nk_web_host_resource_complete", null,
                         ["number", "number", "number", "number"],
                         [request, result, pointer || 0, size || 0]);
    };
    try {
        const address = UTF8ToString(uri);
        const options = {credentials: "same-origin"};
        if (controller)
            options.signal = controller.signal;
        // A connection that drops while the page loads would otherwise lose the resource for good.
        // An answer from the server is final, whatever its status, and so is a local address that
        // cannot be read.
        const waits = new Request(address).url.startsWith("http") ? [250, 1000, 3000] : [];
        const read = attempt => fetch(address, options)
            .then(response => response.ok ? response.arrayBuffer() : null)
            .catch(error => {
                if (attempt >= waits.length || (controller && controller.signal.aborted))
                    throw error;
                return new Promise(resolve => {
                    const timer = setTimeout(resolve, waits[attempt]);
                    // Cancelling ends the wait; the next fetch then rejects at once.
                    if (controller)
                        controller.signal.addEventListener("abort", () => {
                            clearTimeout(timer);
                            resolve();
                        }, {once: true});
                }).then(() => read(attempt + 1));
            });
        read(0).then(buffer => {
            if (!buffer) {
                complete(-1, 0, 0);
                return;
            }
            const bytes = new Uint8Array(buffer);
            if (bytes.length > 0xffffffff) {
                complete(-8, 0, 0);
                return;
            }
            const pointer = bytes.length ? _malloc(bytes.length) : 0;
            if (pointer)
                HEAPU8.set(bytes, pointer);
            complete(0, pointer, bytes.length);
            if (pointer)
                _free(pointer);
        }).catch(() => complete(-1, 0, 0));
    } catch (error) {
        complete(-1, 0, 0);
    }
});

EM_JS(int, nk_web_cancel_resource, (double request), {
    const requests = Module.nativekitResourceFetches;
    const controller = requests && requests[String(request)];
    if (!controller)
        return 0;
    try {
        controller.abort();
        return 1;
    } catch (error) {
        return 0;
    }
});

EM_JS(int, nk_web_has_resource_handle, (const char *uri), {
    const handles = Module._nkNativeKitResourceHandles || {};
    return handles[UTF8ToString(uri)] ? 1 : 0;
});

EM_JS(int, nk_web_write_resource, (const char *uri, const void *data, uint32_t size), {
    const handles = Module._nkNativeKitResourceHandles || {};
    const handle = handles[UTF8ToString(uri)];
    if (!handle || !handle.createWritable)
        return 0;
    const bytes = HEAPU8.slice(data, data + size);
    try {
        handle.createWritable().then(writable =>
            writable.write(bytes).then(() => writable.close()).catch(() => {})
        ).catch(() => {});
        return 1;
    } catch (error) {
        return 0;
    }
});

EM_JS(int, nk_web_commit_resource,
      (const char *uri, const void *data, uint32_t size, double request), {
          const uriText = UTF8ToString(uri);
          if (uriText.startsWith("nativekit-download://")) {
              const bytes = HEAPU8.slice(data, data + size);
              const anchor = document.createElement("a");
              const objectUrl = URL.createObjectURL(new Blob([bytes]));
              anchor.href = objectUrl;
              anchor.download = decodeURIComponent(uriText.substring(uriText.lastIndexOf("/") + 1));
              anchor.style.display = "none";
              document.body.appendChild(anchor);
              anchor.click();
              anchor.remove();
              setTimeout(() => URL.revokeObjectURL(objectUrl), 0);
              _nk_web_host_resource_commit_complete(request, 0, 1);
              return 1;
          }
          const handles = Module._nkNativeKitResourceHandles || {};
          const handle = handles[uriText];
          if (!handle || !handle.createWritable)
              return 0;
          const bytes = HEAPU8.slice(data, data + size);
          let operation;
          try {
              operation = handle.createWritable().then(writable =>
                  writable.write(bytes).then(() => writable.close()));
          } catch (_) {
              return 0;
          }
          Promise.resolve(operation).then(
              () => _nk_web_host_resource_commit_complete(request, 0, 0),
              error => {
                  const name = error && error.name;
                  const result = name === "AbortError" ? -14 :
                      (name === "NotAllowedError" || name === "SecurityError" ? -15 : -1);
                  _nk_web_host_resource_commit_complete(request, result, 0);
              });
          return 1;
      });
// clang-format on

using namespace nk::web::detail;

extern "C" EMSCRIPTEN_KEEPALIVE void
nk_web_host_resource_dialog_complete(uint32_t route, uint32_t request, uint32_t kind,
                                     nk_result result, int accepted, const char *uris) {
    auto *state = state_for_route(route);
    if (!state || !state->callbacks.resource_dialog)
        return;
    nk::web::ResourceDialogEvent event{};
    event.request = static_cast<nk_request_id>(request);
    event.kind = kind;
    event.result = result;
    event.accepted = accepted != 0;
    event.uris = uris;
    state->callbacks.resource_dialog(event, state->user_data);
}

extern "C" EMSCRIPTEN_KEEPALIVE void
nk_web_host_resource_complete(uint32_t request, nk_result result, const void *data, uint32_t size) {
    if (!nk::core::is_resource_load_pending(static_cast<nk_request_id>(request)))
        return;
    nk::core::QueuedEvent event;
    event.kind = NK_EVENT_RESOURCE_DATA_COMPLETE;
    event.request_id = static_cast<nk_request_id>(request);
    event.result = result;
    if (data && size) {
        const auto *first = static_cast<const std::byte *>(data);
        event.data.assign(first, first + size);
    }
    nk::core::push_event(std::move(event));
}

namespace nk::web {

bool share(const char *title, const char *text, const char *uris) noexcept {
    if (headless())
        return false;
    return title && text && uris && nk_web_share(title, text, uris) != 0;
}

bool pick_resources(const char *selector, uint32_t route, nk_request_id request, uint32_t kind,
                    bool multiple, const char *title, const char *accept,
                    const char *suggested_name) noexcept {
    if (headless())
        return false;
    if (!title || !accept || !suggested_name || request == NK_INVALID_REQUEST_ID)
        return false;
    nk_web_pick_resources(selector, static_cast<int>(route), static_cast<double>(request),
                          static_cast<int>(kind), multiple ? 1 : 0, title, accept, suggested_name,
                          NK_OK, NK_ERROR_UNSUPPORTED, NK_ERROR_UNKNOWN, NK_DIALOG_OPEN_RESOURCE,
                          NK_DIALOG_SAVE_RESOURCE, NK_DIALOG_SELECT_RESOURCE_DIRECTORY);
    return true;
}

bool fetch_resource(const char *uri, nk_request_id request) noexcept {
    if (!uri || request == NK_INVALID_REQUEST_ID)
        return false;
    nk_web_fetch_resource(uri, static_cast<double>(request));
    return true;
}

bool cancel_resource_fetch(nk_request_id request) noexcept {
    return nk_web_cancel_resource(static_cast<double>(request)) != 0;
}

bool has_resource_handle(const char *uri) noexcept {
    return uri && nk_web_has_resource_handle(uri) != 0;
}

bool write_resource(const char *uri, const void *data, uint32_t size) noexcept {
    if (headless())
        return false;
    if (!uri || (size && !data))
        return false;
    return nk_web_write_resource(uri, data, size) != 0;
}

bool commit_resource(const char *uri, const void *data, uint32_t size,
                     nk_request_id request) noexcept {
    if (headless())
        return false;
    return uri && (!size || data) && request != NK_INVALID_REQUEST_ID &&
           nk_web_commit_resource(uri, data, size, static_cast<double>(request)) != 0;
}

} // namespace nk::web
