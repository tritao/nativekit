#include "web/host_internal.h"

#include <emscripten/emscripten.h>

// clang-format off
EM_JS(int, nk_web_webview_create,
      (uint32_t id, const char *selector_ptr, int32_t x, int32_t y, int32_t width, int32_t height,
       int visible, uint32_t flags, const char *initial_url_ptr), {
          if (typeof document === "undefined")
              return 0;
          const selector = selector_ptr ? UTF8ToString(selector_ptr) : "";
          const initialUrl = initial_url_ptr ? UTF8ToString(initial_url_ptr) : "";
          if (!Module._nkWebViews)
              Module._nkWebViews = new Map();
          if (!Module._nkWebViewSyncBounds) {
              Module._nkWebViewSyncBounds = entry => {
                  const canvas = entry.selector ? document.querySelector(entry.selector) : null;
                  const rect = canvas ? canvas.getBoundingClientRect() : {left: 0, top: 0};
                  entry.iframe.style.left = (rect.left + entry.x) + "px";
                  entry.iframe.style.top = (rect.top + entry.y) + "px";
                  entry.iframe.style.width = entry.width + "px";
                  entry.iframe.style.height = entry.height + "px";
              };
          }
          if (!Module._nkWebViewListenersInstalled) {
              Module._nkWebViewListenersInstalled = true;
              const syncAll = () => {
                  if (!Module._nkWebViews)
                      return;
                  for (const entry of Module._nkWebViews.values()) {
                      if (entry.visible)
                          Module._nkWebViewSyncBounds(entry);
                  }
              };
              window.addEventListener("resize", syncAll);
              window.addEventListener("scroll", syncAll, true);
              window.addEventListener("message", event => {
                  const data = event.data;
                  if (!data || typeof data !== "object" || typeof data.__nkWebViewId !== "number")
                      return;
                  const entry = Module._nkWebViews && Module._nkWebViews.get(data.__nkWebViewId);
                  if (!entry || event.source !== entry.iframe.contentWindow)
                      return;
                  const status = typeof data.__nkWebViewStatus === "number" ? data.__nkWebViewStatus : 0;
                  const payload = typeof data.payload === "string" ? data.payload : "";
                  ccall("nk_web_host_webview_message", null, ["number", "number", "string"],
                        [data.__nkWebViewId, status, payload]);
              });
          }
          const iframe = document.createElement("iframe");
          iframe.setAttribute("data-nk-webview-id", String(id));
          const disableScript = (flags & 8) !== 0;
          const sandboxed = (flags & 32) !== 0;
          if (sandboxed || disableScript)
              iframe.setAttribute("sandbox", disableScript ? "" : "allow-scripts");
          iframe.style.position = "fixed";
          iframe.style.border = "0";
          iframe.style.margin = "0";
          iframe.style.padding = "0";
          iframe.style.background = "#ffffff";
          iframe.style.zIndex = "1000";
          iframe.style.display = visible ? "block" : "none";
          const entry = {iframe, selector, x, y, width, height, visible: !!visible};
          iframe.addEventListener("load", () => {
              if (!Module._nkWebViews || !Module._nkWebViews.has(id))
                  return;
              let url = iframe.getAttribute("src") || "";
              let title = "";
              try {
                  if (iframe.contentWindow && iframe.contentWindow.location &&
                      iframe.contentWindow.location.href) {
                      url = iframe.contentWindow.location.href;
                  }
                  if (iframe.contentDocument && typeof iframe.contentDocument.title === "string") {
                      title = iframe.contentDocument.title;
                  }
              } catch (_) {}
              ccall("nk_web_host_webview_navigated", null, ["number", "string"], [id, url]);
              if (title)
                  ccall("nk_web_host_webview_title", null, ["number", "string"], [id, title]);
          });
          document.body.appendChild(iframe);
          Module._nkWebViews.set(id, entry);
          Module._nkWebViewSyncBounds(entry);
          if (initialUrl)
              iframe.src = initialUrl;
          return 1;
      });

EM_JS(void, nk_web_webview_destroy, (uint32_t id), {
    if (!Module._nkWebViews)
        return;
    const entry = Module._nkWebViews.get(id);
    if (!entry)
        return;
    Module._nkWebViews.delete(id);
    entry.iframe.remove();
});

EM_JS(int, nk_web_webview_show, (uint32_t id, int visible), {
    const entry = Module._nkWebViews && Module._nkWebViews.get(id);
    if (!entry)
        return 0;
    entry.visible = !!visible;
    entry.iframe.style.display = entry.visible ? "block" : "none";
    if (entry.visible && Module._nkWebViewSyncBounds)
        Module._nkWebViewSyncBounds(entry);
    return 1;
});

EM_JS(int, nk_web_webview_set_bounds,
      (uint32_t id, int32_t x, int32_t y, int32_t width, int32_t height), {
          const entry = Module._nkWebViews && Module._nkWebViews.get(id);
          if (!entry)
              return 0;
          entry.x = x;
          entry.y = y;
          entry.width = width;
          entry.height = height;
          if (Module._nkWebViewSyncBounds)
              Module._nkWebViewSyncBounds(entry);
          return 1;
      });

EM_JS(int, nk_web_webview_navigate, (uint32_t id, const char *url_ptr), {
    const entry = Module._nkWebViews && Module._nkWebViews.get(id);
    if (!entry)
        return 0;
    entry.iframe.removeAttribute("srcdoc");
    entry.iframe.src = url_ptr ? UTF8ToString(url_ptr) : "about:blank";
    return 1;
});

EM_JS(int, nk_web_webview_set_html,
      (uint32_t id, const char *html_ptr, const char *base_url_ptr), {
          const entry = Module._nkWebViews && Module._nkWebViews.get(id);
          if (!entry)
              return 0;
          const html = html_ptr ? UTF8ToString(html_ptr) : "";
          const baseUrl = base_url_ptr ? UTF8ToString(base_url_ptr) : "";
          const dq = String.fromCharCode(34);
          const escapedBase = baseUrl
              ? "<base href=" + dq + baseUrl.split("&").join("&amp;").split(dq).join("&quot;") + dq + ">"
              : "";
          const bridge = "<script>(function(){window.webkit=window.webkit||{};" +
              "window.webkit.messageHandlers=window.webkit.messageHandlers||{};" +
              "window.webkit.messageHandlers.nativekit={postMessage:function(v){" +
              "try{var t=typeof v;if(v===undefined||t===" + dq + "function" + dq +
              "||t===" + dq + "symbol" + dq + "||t===" + dq + "bigint" + dq + ")" +
              "{window.parent.postMessage({__nkWebViewId:" + id + ",__nkWebViewStatus:-1," +
              "payload:" + dq + "JavaScript message is not JSON-serializable" + dq + "}," + dq + "*" + dq + ");return;}" +
              "var s=JSON.stringify(v);if(typeof s!==" + dq + "string" + dq + ")" +
              "{window.parent.postMessage({__nkWebViewId:" + id + ",__nkWebViewStatus:-1," +
              "payload:" + dq + "JavaScript message is not JSON-serializable" + dq + "}," + dq + "*" + dq + ");return;}" +
              "window.parent.postMessage({__nkWebViewId:" + id + ",__nkWebViewStatus:0,payload:s}," + dq + "*" + dq + ");}" +
              "catch(e){window.parent.postMessage({__nkWebViewId:" + id + ",__nkWebViewStatus:-1," +
              "payload:String(e&&e.message||e)}," + dq + "*" + dq + ");}}};})();</" + "script>";
          const injection = escapedBase + bridge;
          let doc = html;
          const headMatch = /<head[^>]*>/i.exec(html);
          if (headMatch) {
              const pos = headMatch.index + headMatch[0].length;
              doc = html.slice(0, pos) + injection + html.slice(pos);
          } else {
              doc = injection + html;
          }
          entry.iframe.removeAttribute("src");
          entry.iframe.srcdoc = doc;
          return 1;
      });

EM_JS(int, nk_web_webview_go_back, (uint32_t id), {
    const entry = Module._nkWebViews && Module._nkWebViews.get(id);
    if (!entry)
        return 0;
    try {
        if (entry.iframe.contentWindow)
            entry.iframe.contentWindow.history.back();
        return 1;
    } catch (_) {
        return 0;
    }
});

EM_JS(int, nk_web_webview_go_forward, (uint32_t id), {
    const entry = Module._nkWebViews && Module._nkWebViews.get(id);
    if (!entry)
        return 0;
    try {
        if (entry.iframe.contentWindow)
            entry.iframe.contentWindow.history.forward();
        return 1;
    } catch (_) {
        return 0;
    }
});

EM_JS(int, nk_web_webview_reload, (uint32_t id), {
    const entry = Module._nkWebViews && Module._nkWebViews.get(id);
    if (!entry)
        return 0;
    if (entry.iframe.hasAttribute("srcdoc")) {
        const current = entry.iframe.srcdoc;
        entry.iframe.srcdoc = current;
        return 1;
    }
    try {
        if (entry.iframe.contentWindow && entry.iframe.contentWindow.location) {
            entry.iframe.contentWindow.location.reload();
            return 1;
        }
    } catch (_) {}
    if (entry.iframe.src) {
        entry.iframe.src = entry.iframe.src;
        return 1;
    }
    return 1;
});

EM_JS(int, nk_web_webview_stop, (uint32_t id), {
    const entry = Module._nkWebViews && Module._nkWebViews.get(id);
    if (!entry)
        return 0;
    try {
        if (entry.iframe.contentWindow)
            entry.iframe.contentWindow.stop();
        return 1;
    } catch (_) {
        return 0;
    }
});

EM_JS(int, nk_web_webview_eval, (uint32_t id, uint32_t request, const char *script_ptr), {
    const entry = Module._nkWebViews && Module._nkWebViews.get(id);
    if (!entry)
        return 0;
    const script = script_ptr ? UTF8ToString(script_ptr) : "";
    queueMicrotask(() => {
        if (!Module._nkWebViews || !Module._nkWebViews.has(id))
            return;
        try {
            const win = entry.iframe.contentWindow;
            if (!win) {
                ccall("nk_web_host_webview_eval_complete", null,
                      ["number", "number", "number", "string"],
                      [id, request, -1, "WebView contentWindow is unavailable"]);
                return;
            }
            const value = win.eval(script);
            const type = typeof value;
            if (value === undefined || type === "function" || type === "symbol" || type === "bigint") {
                ccall("nk_web_host_webview_eval_complete", null,
                      ["number", "number", "number", "string"],
                      [id, request, -1, "JavaScript result is not JSON-serializable"]);
                return;
            }
            const json = JSON.stringify(value);
            if (typeof json !== "string") {
                ccall("nk_web_host_webview_eval_complete", null,
                      ["number", "number", "number", "string"],
                      [id, request, -1, "JavaScript result is not JSON-serializable"]);
                return;
            }
            ccall("nk_web_host_webview_eval_complete", null,
                  ["number", "number", "number", "string"], [id, request, 0, json]);
        } catch (error) {
            ccall("nk_web_host_webview_eval_complete", null,
                  ["number", "number", "number", "string"],
                  [id, request, -1, String((error && error.message) || error)]);
        }
    });
    return 1;
});
// clang-format on

using namespace nk::web::detail;

namespace nk::web {

bool webview_create(uint32_t id, const char *selector, int32_t x, int32_t y, int32_t width,
                    int32_t height, bool visible, nk_webview_flags flags,
                    const char *initial_url) noexcept {
    if (headless())
        return false;
    return nk_web_webview_create(id, selector ? selector : "", x, y, width, height, visible ? 1 : 0,
                                 flags, initial_url ? initial_url : "") != 0;
}

void webview_destroy(uint32_t id) noexcept {
    nk_web_webview_destroy(id);
}

bool webview_show(uint32_t id, bool visible) noexcept {
    return nk_web_webview_show(id, visible ? 1 : 0) != 0;
}

bool webview_set_bounds(uint32_t id, int32_t x, int32_t y, int32_t width, int32_t height) noexcept {
    return nk_web_webview_set_bounds(id, x, y, width, height) != 0;
}

bool webview_navigate(uint32_t id, const char *url) noexcept {
    return nk_web_webview_navigate(id, url ? url : "") != 0;
}

bool webview_set_html(uint32_t id, const char *html, const char *base_url) noexcept {
    return nk_web_webview_set_html(id, html ? html : "", base_url ? base_url : "") != 0;
}

bool webview_go_back(uint32_t id) noexcept {
    return nk_web_webview_go_back(id) != 0;
}

bool webview_go_forward(uint32_t id) noexcept {
    return nk_web_webview_go_forward(id) != 0;
}

bool webview_reload(uint32_t id) noexcept {
    return nk_web_webview_reload(id) != 0;
}

bool webview_stop(uint32_t id) noexcept {
    return nk_web_webview_stop(id) != 0;
}

bool webview_eval(uint32_t id, uint32_t request, const char *script) noexcept {
    return nk_web_webview_eval(id, request, script ? script : "") != 0;
}

} // namespace nk::web
