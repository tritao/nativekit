#include "web/host_internal.h"

#include <emscripten/emscripten.h>

#include <cstddef>

// The private wasm32 views below use 32-bit word offsets. Keep the layout
// checks next to the reader. No Wasm buffer views survive this call.
using nk::web::AccessibilityFields;
static_assert(sizeof(nk::web::AccessibilityNodeView) == 7 * 4);
static_assert(sizeof(nk::web::AccessibilityOrder) == 3 * 4);
static_assert(sizeof(nk::web::WebAccessibilityActionSpec) == 3 * 4);
static_assert(sizeof(nk::web::WebAccessibilityTextRange) == 6 * 4);
static_assert(offsetof(AccessibilityFields, states) == 4 * 4);
static_assert(offsetof(AccessibilityFields, x) == 7 * 4);
static_assert(offsetof(AccessibilityFields, numeric_value) == 12 * 4);
static_assert(offsetof(AccessibilityFields, text_start) == 18 * 4);
static_assert(offsetof(AccessibilityFields, set_size) == 22 * 4);
static_assert(offsetof(AccessibilityFields, hierarchy_level) == 30 * 4);
static_assert(offsetof(AccessibilityFields, clip_x) == 32 * 4);

// clang-format off
EM_JS(void, nk_web_set_accessibility_tree,
      (const char *selector, int route, double surface, int width, int height, int visible, double focus,
       int reset, const void *views, unsigned nodeCount, const void *orders, unsigned orderCount,
       const void *removed, unsigned removedCount, const void *specs, unsigned specCount), {
          const canvas = document.querySelector(UTF8ToString(selector));
          if (!canvas)
              return;

          const id = "__nativekit_accessibility_" + String(surface);
          const u = HEAPU32, f = HEAPF32;
          const ids = (ptr, count) => u.slice(ptr >>> 2, (ptr >>> 2) + count);
          const optional = value => value === 0xffffffff ? null : value;
          const tree = {reset, nodes: [], removed: ids(removed, removedCount), order: []};
          if (reset) {
              tree.actions = {};
              tree.bits = {};
              for (let i = 0, p = specs >>> 2; i < specCount; ++i, p += 3) {
                  const name = UTF8ToString(u[p + 2]);
                  tree.actions[name] = u[p];
                  tree.bits[name] = u[p + 1];
              }
          }
          for (let i = 0, p = orders >>> 2; i < orderCount; ++i, p += 3)
              tree.order.push([u[p], ids(u[p + 1], u[p + 2])]);
          for (let i = 0, v = views >>> 2; i < nodeCount; ++i, v += 7) {
              const p = u[v] >>> 2;
              const states = u[p + 4], actions = u[p + 5], flags = u[p + 6];
              const node = {
                  id: u[p], parent: u[p + 1], index: u[p + 2], role: UTF8ToString(u[v + 1]),
                  label: UTF8ToString(u[v + 2]), value: UTF8ToString(u[v + 3]),
                  orientation: u[v + 4] ? UTF8ToString(u[v + 4]) : null,
                  actions,
                  focusable: !!(states & 1), focused: u[p] === focus || !!(states & 2),
                  selected: !!(states & 4), checked: !!(states & 8), disabled: !!(states & 16),
                  readOnly: !!(states & 32), multiline: !!(states & 64), password: !!(states & 128),
                  expanded: !!(states & 256), modal: !!(states & 512), required: !!(states & 1024),
                  invalid: !!(states & 2048), busy: !!(states & 4096), hasPopup: !!(states & 8192),
                  relative: !!(flags & 1), clipsX: !!(flags & 2), clipsY: !!(flags & 4),
                  x: f[p + 7], y: f[p + 8], width: f[p + 9], height: f[p + 10],
                  setSize: u[p + 22], positionInSet: u[p + 23],
                  rowCount: u[p + 24], columnCount: u[p + 25],
                  rowIndex: optional(u[p + 26]), columnIndex: optional(u[p + 27]),
                  rowSpan: u[p + 28], columnSpan: u[p + 29], hierarchyLevel: u[p + 30],
                  clipX: f[p + 32], clipY: f[p + 33], clipWidth: f[p + 34], clipHeight: f[p + 35]
              };
              if (node.role === "slider" || node.role === "progress_bar") {
                  const d = (p >>> 1) + 6;
                  node.numericValue = HEAPF64[d];
                  node.numericMinimum = HEAPF64[d + 1];
                  node.numericMaximum = HEAPF64[d + 2];
              }
              if (node.role === "text_field") {
                  node.textStart = u[p + 18];
                  node.documentLength = u[p + 19];
                  node.selectionStart = optional(u[p + 20]);
                  node.selectionEnd = optional(u[p + 21]);
              }
              if (u[v + 6]) {
                  node.textRanges = [];
                  for (let j = 0, r = u[v + 5] >>> 2; j < u[v + 6]; ++j, r += 6)
                      node.textRanges.push({start: u[r], end: u[r + 1], x: f[r + 2], y: f[r + 3],
                                            width: f[r + 4], height: f[r + 5]});
              }
              tree.nodes.push(node);
          }
          // A patch: the nodes new or changed, the ids removed, and the children of each parent whose children
          // changed, in order; `reset` starts from no nodes. The container keeps every node and element between
          // patches, so an update costs what it changes. An empty tree is cleared through
          // nk_web_clear_accessibility_tree.

          let container = document.getElementById(id);
          if (!container) {
              container = document.createElement("div");
              container.id = id;
              container.setAttribute("role", "group");
              container.setAttribute("aria-label", "NativeKit custom surface");
              container.tabIndex = -1;
              container.style.position = "fixed";
              container.style.zIndex = "2147483646";
              container.style.pointerEvents = "none";
              container.style.opacity = "0";
              container.style.margin = "0";
              container.style.padding = "0";
              container.style.border = "0";
              container.style.outline = "none";
              container.style.contain = "strict";
              container.style.willChange = "opacity";
              document.body.appendChild(container);
          }

          const actionIds = tree.actions || container._nkActionIds || {};
          const roleNames = {
              group: "group",
              button: "button",
              checkbox: "checkbox",
              radio: "radio",
              text_field: "textbox",
              link: "link",
              image: "img",
              heading: "heading",
              list: "list",
              list_item: "listitem",
              slider: "slider",
              scroll_area: "region",
              dialog: "dialog",
              menu: "menu",
              menu_bar: "menubar",
              menu_item: "menuitem",
              tab_list: "tablist",
              tab: "tab",
              tab_panel: "tabpanel",
              switch: "switch",
              progress_bar: "progressbar",
              combo_box: "combobox",
              collection: "group",
              collection_item: "listitem",
              grid: "grid",
              row: "row",
              cell: "gridcell",
              column_header: "columnheader",
              row_header: "rowheader",
              tree: "tree",
              tree_item: "treeitem",
              separator: "separator",
              toolbar: "toolbar",
              status: "status",
              alert: "alert"
          };
          // A geometry patch must not re-announce live text or disturb a field's selection.
          const attribute = (element, name, value) => {
              // The bridge owns these attributes. Compare with the last values it wrote
              // instead of querying the DOM for every absent property of each new row.
              const attrs = element._nkAttributes;
              if (value == null) {
                  if (attrs[name] !== undefined) {
                      element.removeAttribute(name);
                      delete attrs[name];
                  }
              } else {
                  const text = String(value);
                  if (attrs[name] !== text) {
                      element.setAttribute(name, text);
                      attrs[name] = text;
                  }
              }
          };
          const setBoolean = (element, name, value) => attribute(element, name, value ? "true" : null);
          const emit = (node, name, value, start, end, granularity) => {
              const action = container._nkActionIds[name];
              if (action === undefined ||
                  (node.disabled && name !== "focus" && name !== "clear_focus"))
                  return;
              ccall("nk_web_host_accessibility_action", null,
                    ["number", "number", "number", "number", "string", "number", "number", "number"],
                    [route, surface, node.id, action, value || "", start, end, granularity || 0]);
          };
          const codePointOffset = (value, utf16Offset) =>
              Array.from(value.slice(0, utf16Offset)).length;
          const utf16Offset = (value, codepoints) => {
              let offset = 0;
              let count = 0;
              for (const character of value) {
                  if (count >= codepoints)
                      break;
                  offset += character.length;
                  count++;
              }
              return offset;
          };
          const can = (node, name) => !!(node.actions & container._nkActionBits[name]);

          // Delegate handlers once on the container instead of attaching 4 listeners per DOM node.
          if (!container._nkDelegated) {
              container._nkDelegated = true;
              container.addEventListener("focus", event => {
                  const element = event.target;
                  const currentNode = element && element._nkNode;
                  if (currentNode && !element._nkSuppressFocus && can(currentNode, "focus"))
                      emit(currentNode, "focus", "", -1, -1, 0);
              }, true);
              container.addEventListener("click", event => {
                  let element = event.target;
                  while (element && element !== container && !element._nkNode)
                      element = element.parentElement;
                  const currentNode = element && element._nkNode;
                  if (!currentNode)
                      return;
                  event.preventDefault();
                  event.stopPropagation();
                  let action = "activate";
                  if ((currentNode.role === "checkbox" || currentNode.role === "switch") && can(currentNode, "toggle"))
                      action = "toggle";
                  else if ((currentNode.role === "radio" || currentNode.role === "tab" ||
                            currentNode.role === "list_item" || currentNode.role === "collection_item") &&
                           can(currentNode, "select"))
                      action = "select";
                  else if (currentNode.role === "tree_item" && currentNode.expanded && can(currentNode, "collapse"))
                      action = "collapse";
                  else if (currentNode.role === "tree_item" && !currentNode.expanded && can(currentNode, "expand"))
                      action = "expand";
                  if (can(currentNode, action))
                      emit(currentNode, action, "", -1, -1, 0);
              });
              container.addEventListener("contextmenu", event => {
                  for (let element = event.target; element && element !== container; element = element.parentElement) {
                      const currentNode = element._nkNode;
                      if (!currentNode || !can(currentNode, "show_context_menu"))
                          continue;
                      event.preventDefault();
                      event.stopPropagation();
                      emit(currentNode, "show_context_menu", "", -1, -1, 0);
                      return;
                  }
              });
              // The accessibility container is a sibling of the canvas, so canvas keyboard
              // callbacks cannot see keys (such as Ctrl+C on selectable text, Escape, or global
              // shortcuts) while a projected DOM node holds focus.
              container.addEventListener("keydown", event => {
                  const keyBridge = Module["__nkWebKey"];
                  if (event.isComposing || event.keyCode === 229 || event.key === "Tab")
                      return;
                  const shortcut = event.ctrlKey || event.metaKey;
                  const unmodified = !shortcut && !event.altKey;
                  const tag = event.target && event.target.tagName;
                  const textControl = tag === "INPUT" || tag === "TEXTAREA";
                  const nativeControl = tag === "BUTTON" || tag === "A";
                  const functionKey = keyBridge && keyBridge["isFunctionKey"](event.key);
                  const contextMenu = keyBridge && keyBridge["isContextMenu"](event);
                  if (textControl) {
                      if (!keyBridge || (!shortcut && event.key !== "Escape" && !functionKey && !contextMenu))
                          return;
                      if (keyBridge["isPasteShortcut"](event))
                          return;
                      keyBridge["emit"](container._nkRoute || 0, event, true);
                      event.preventDefault();
                      return;
                  }
                  if (nativeControl && unmodified && (event.key === "Enter" || event.key === " "))
                      return;
                  if (!nativeControl && unmodified && !event.shiftKey) {
                      for (let element = event.target; element && element !== container; element = element.parentElement) {
                          const currentNode = element._nkNode;
                          if (!currentNode)
                              continue;
                          let action = null;
                          if (event.key === "Enter" || event.key === " ") {
                              action = "activate";
                              if ((currentNode.role === "checkbox" || currentNode.role === "switch") && can(currentNode, "toggle"))
                                  action = "toggle";
                              else if (currentNode.role === "tree_item" && !currentNode.expanded && can(currentNode, "expand"))
                                  action = "expand";
                              if (!can(currentNode, action))
                                  action = null;
                          } else if (event.key === "ArrowUp" || event.key === "ArrowRight") {
                              action = can(currentNode, "increment") ? "increment"
                                     : can(currentNode, "scroll_backward") ? "scroll_backward" : null;
                          } else if (event.key === "ArrowDown" || event.key === "ArrowLeft") {
                              action = can(currentNode, "decrement") ? "decrement"
                                     : can(currentNode, "scroll_forward") ? "scroll_forward" : null;
                          } else if (event.key === "PageDown") {
                              action = can(currentNode, "scroll_forward") ? "scroll_forward" : null;
                          } else if (event.key === "PageUp") {
                              action = can(currentNode, "scroll_backward") ? "scroll_backward" : null;
                          }
                          if (action) {
                              event.preventDefault();
                              event.stopPropagation();
                              emit(currentNode, action, "", -1, -1, 0);
                              return;
                          }
                      }
                  }
                  if (!keyBridge || keyBridge["isPasteShortcut"](event))
                      return;
                  keyBridge["emit"](container._nkRoute || 0, event, true);
                  if (shortcut || contextMenu || functionKey || event.key === "Escape")
                      event.preventDefault();
              });
              container.addEventListener("keyup", event => {
                  const keyBridge = Module["__nkWebKey"];
                  if (!keyBridge || event.isComposing || event.keyCode === 229 || event.key === "Tab")
                      return;
                  const tag = event.target && event.target.tagName;
                  const shortcut = event.ctrlKey || event.metaKey;
                  const functionKey = keyBridge["isFunctionKey"](event.key);
                  if ((tag === "INPUT" || tag === "TEXTAREA") &&
                      !shortcut && event.key !== "Escape" && !functionKey)
                      return;
                  if ((tag === "BUTTON" || tag === "A") &&
                      !shortcut && !event.altKey && (event.key === "Enter" || event.key === " "))
                      return;
                  keyBridge["emit"](container._nkRoute || 0, event, false);
              });
          }

          // Cache canvas rect between resize/scroll/reset events to avoid per-frame layout queries.
          const bounds = (tree.reset || !container._nkBounds || container._nkCanvas !== canvas)
                             ? (container._nkBounds = canvas.getBoundingClientRect())
                             : container._nkBounds;
          const resized = container._nkSurfaceWidth !== width || container._nkSurfaceHeight !== height;
          container._nkSurfaceWidth = width;
          container._nkSurfaceHeight = height;
          container._nkRoute = route;
          container._nkActionIds = actionIds;
          container._nkActionBits = tree.bits || container._nkActionBits || {};
          container._nkFocus = focus;
          const elements = container._nkElements || new Map();
          const nodes = container._nkNodes || new Map();
          if (tree.reset) {
              for (const element of elements.values())
                  element.remove();
              elements.clear();
              nodes.clear();
          }
          for (const removed of tree.removed || []) {
              const key = String(removed);
              const element = elements.get(key);
              if (element)
                  element.remove();
              elements.delete(key);
              nodes.delete(key);
          }
          const replaced = [];
          for (const node of tree.nodes) {
              const key = String(node.id);
              const tagName = node.role === "text_field"
                                  ? (node.multiline ? "textarea" : "input")
                            : node.role === "button" ? "button" : "div";
              let element = elements.get(key);
              if (!element || element._nkRole !== node.role ||
                  element.tagName.toLowerCase() !== tagName) {
                  if (element) {
                      element.remove();
                      replaced.push(key);
                  }
                  // Clone only static defaults. A new row needs a fresh DOM identity, with
                  // no focus, live text, event state or ARIA attributes from a previous row.
                  const templates = container._nkTemplates || (container._nkTemplates = new Map());
                  const templateKey = node.role + ":" + tagName;
                  let template = templates.get(templateKey);
                  if (!template) {
                      template = document.createElement(tagName);
                      const role = roleNames[node.role];
                      if (role)
                          template.setAttribute("role", role);
                      template.tabIndex = -1;
                      template.style.cssText = "box-sizing:border-box;pointer-events:none;margin:0;padding:0;" +
                                               "border:0;background:transparent;color:transparent;outline:none;" +
                                               "position:absolute;overflow:visible";
                      templates.set(templateKey, template);
                  }
                  element = template.cloneNode(false);
                  element._nkRole = node.role;
                  element._nkAttributes = Object.create(null);
                  element.setAttribute("data-nativekit-accessibility-node", key);
              }
              const previous = element._nkNode;
              if (!previous || previous.parent !== node.parent)
                  element.setAttribute("data-nativekit-accessibility-parent", String(node.parent));
              element._nkNode = node;
              const tabIndex = node.focusable || can(node, "focus") ? 0 : -1;
              if ((previous ? element.tabIndex : -1) !== tabIndex)
                  element.tabIndex = tabIndex;
              attribute(element, "aria-label", node.label || null);
              const value = node.value || "";
              if (node.role === "text_field") {
                  const type = node.password ? "password" : "text";
                  if (element.tagName === "INPUT" && element.type !== type)
                      element.type = type;
                  if (element.value !== value)
                      element.value = value;
                  if (element.readOnly !== !!node.readOnly)
                      element.readOnly = !!node.readOnly;
                  if (node.selectionStart !== null && node.selectionEnd !== null) {
                      const start = Math.max(0, node.selectionStart - node.textStart);
                      const end = Math.max(start, node.selectionEnd - node.textStart);
                      const from = utf16Offset(element.value, start);
                      const to = utf16Offset(element.value, end);
                      if (element.selectionStart !== from || element.selectionEnd !== to)
                          element.setSelectionRange(from, to);
                  }
              } else {
                  // Its own text node, as textContent would also drop the children's elements.
                  if (value && !element._nkText) {
                      element._nkText = document.createTextNode(value);
                      element.insertBefore(element._nkText, element.firstChild);
                  } else if (element._nkText && element._nkText.data !== value) {
                      element._nkText.data = value;
                  }
                  attribute(element, "aria-valuetext", value || null);
              }
              // A role change creates a fresh element, so role-specific attributes cannot leak.
              if (node.role === "slider" || node.role === "progress_bar") {
                  attribute(element, "aria-valuenow", node.numericValue);
                  attribute(element, "aria-valuemin", node.numericMinimum);
                  attribute(element, "aria-valuemax", node.numericMaximum);
              }
              if (node.role === "checkbox" || node.role === "radio" || node.role === "switch")
                  attribute(element, "aria-checked", node.checked ? "true" : "false");
              setBoolean(element, "aria-selected", node.selected);
              setBoolean(element, "aria-disabled", node.disabled);
              setBoolean(element, "aria-readonly", node.readOnly);
              setBoolean(element, "aria-multiline", node.multiline);
              setBoolean(element, "aria-expanded", node.expanded);
              setBoolean(element, "aria-modal", node.modal);
              setBoolean(element, "aria-required", node.required);
              setBoolean(element, "aria-invalid", node.invalid);
              setBoolean(element, "aria-busy", node.busy);
              setBoolean(element, "aria-haspopup", node.hasPopup);
              attribute(element, "aria-orientation", node.orientation || null);
              attribute(element, "aria-level", node.hierarchyLevel || null);
              attribute(element, "aria-posinset", node.positionInSet || null);
              attribute(element, "aria-setsize", node.setSize || null);
              attribute(element, "aria-rowcount", node.rowCount || null);
              attribute(element, "aria-colcount", node.columnCount || null);
              attribute(element, "aria-rowindex", node.rowIndex == null ? null : node.rowIndex + 1);
              attribute(element, "aria-colindex", node.columnIndex == null ? null : node.columnIndex + 1);
              attribute(element, "aria-rowspan", node.rowSpan || null);
              attribute(element, "aria-colspan", node.columnSpan || null);
              if (!previous && (node.role === "status" || node.role === "alert"))
                  element.setAttribute("aria-live", node.role === "status" ? "polite" : "assertive");
              attribute(element, "data-nativekit-accessibility-text-ranges",
                        node.textRanges && node.textRanges.length ? JSON.stringify(node.textRanges) : null);

              if (!element._nkListenersAttached) {
                  if (node.role === "text_field") {
                      element.addEventListener("input", () => {
                          const currentNode = element._nkNode;
                          if (can(currentNode, "set_value"))
                              emit(currentNode, "set_value", element.value, -1, -1, 0);
                      });
                      const emitSelection = () => {
                          if (document.activeElement !== element)
                              return;
                          const currentNode = element._nkNode;
                          const start = currentNode.textStart + codePointOffset(element.value, element.selectionStart);
                          const end = currentNode.textStart + codePointOffset(element.value, element.selectionEnd);
                          if (can(currentNode, "set_selection"))
                              emit(currentNode, "set_selection", "", start, end, 0);
                      };
                      element.addEventListener("select", emitSelection);
                      element.addEventListener("keyup", emitSelection);
                  }
                  element._nkListenersAttached = true;
              }
              elements.set(key, element);
              nodes.set(key, node);
          }
          container._nkElements = elements;
          container._nkNodes = nodes;

          // One subscription per surface. Callbacks always use the current canvas, maps
          // and logical dimensions, including after a reset or a canvas replacement.
          if (!container._nkLayout) {
              container._nkPosition = (placed, rect, restore = false) => {
                  const width = container._nkSurfaceWidth;
                  const height = container._nkSurfaceHeight;
                  const elements = container._nkElements;
                  if (restore || container._nkBoxLeft !== rect.left) {
                      container._nkBoxLeft = rect.left;
                      container.style.left = rect.left + "px";
                  }
                  if (restore || container._nkBoxTop !== rect.top) {
                      container._nkBoxTop = rect.top;
                      container.style.top = rect.top + "px";
                  }
                  if (restore || container._nkBoxWidth !== rect.width) {
                      container._nkBoxWidth = rect.width;
                      container.style.width = rect.width + "px";
                  }
                  if (restore || container._nkBoxHeight !== rect.height) {
                      container._nkBoxHeight = rect.height;
                      container.style.height = rect.height + "px";
                  }
                  const scaleX = width > 0 ? rect.width / width : 1;
                  const scaleY = height > 0 ? rect.height / height : 1;
                  for (const node of placed) {
                      const element = elements.get(String(node.id));
                      if (!element)
                          continue;
                      // Under contain:strict, container is the containing block for fixed children too.
                      const previous = element._nkPlaced;
                      if (previous ? previous.relative !== node.relative : !node.relative)
                          element.style.position = node.relative ? "absolute" : "fixed";
                      // A clip at the node's own edges is its overflow; another rectangle is a clip
                      // path in the element's pixels, unbounded on an axis it does not clip.
                      const own = node.clipX === 0 && node.clipY === 0 &&
                                  node.clipWidth === node.width && node.clipHeight === node.height;
                      const overflowX = node.clipsX && own ? "clip" : "visible";
                      const overflowY = node.clipsY && own ? "clip" : "visible";
                      let clipPath = "";
                      if (!own && (node.clipsX || node.clipsY)) {
                          const far = 1e7;
                          const x0 = node.clipsX ? node.clipX * scaleX : -far;
                          const x1 = node.clipsX ? (node.clipX + node.clipWidth) * scaleX : far;
                          const y0 = node.clipsY ? node.clipY * scaleY : -far;
                          const y1 = node.clipsY ? (node.clipY + node.clipHeight) * scaleY : far;
                          clipPath = "polygon(" + x0 + "px " + y0 + "px, " + x1 + "px " + y0 + "px, " + x1 +
                                     "px " + y1 + "px, " + x0 + "px " + y1 + "px)";
                      }
                      if (restore || element._nkOverflowX !== overflowX) {
                          element._nkOverflowX = overflowX;
                          element.style.overflowX = overflowX;
                      }
                      if (restore || element._nkOverflowY !== overflowY) {
                          element._nkOverflowY = overflowY;
                          element.style.overflowY = overflowY;
                      }
                      if (restore || element._nkClipPath !== clipPath) {
                          element._nkClipPath = clipPath;
                          element.style.clipPath = clipPath;
                      }
                      element._nkPlaced = node;
                      const left = node.x * scaleX;
                      const top = node.y * scaleY;
                      const w = Math.max(0, node.width * scaleX);
                      const h = Math.max(0, node.height * scaleY);
                      // Scroll patches often move a row on just one axis.
                      // Avoid dirtying style for the dimensions that stayed put.
                      if (restore || element._nkLeft !== left) {
                          element._nkLeft = left;
                          element.style.left = left + "px";
                      }
                      if (restore || element._nkTop !== top) {
                          element._nkTop = top;
                          element.style.top = top + "px";
                      }
                      if (restore || element._nkWidth !== w) {
                          element._nkWidth = w;
                          element.style.width = w + "px";
                      }
                      if (restore || element._nkHeight !== h) {
                          element._nkHeight = h;
                          element.style.height = h + "px";
                      }
                  }
              };
              // Full layout events also repair inline bounds changed outside the patch path.
              const layout = () => {
                  container._nkBounds = container._nkCanvas.getBoundingClientRect();
                  container._nkPosition(container._nkNodes.values(), container._nkBounds, true);
              };
              container._nkLayout = layout;
              window.addEventListener("resize", layout);
              window.addEventListener("scroll", layout, true);
              if (typeof ResizeObserver !== "undefined")
                  container._nkResizeObserver = new ResizeObserver(layout);
          }
          const changedCanvas = container._nkCanvas !== canvas;
          if (changedCanvas) {
              container._nkCanvas = canvas;
              if (container._nkResizeObserver) {
                  container._nkResizeObserver.disconnect();
                  container._nkResizeObserver.observe(canvas);
              }
          }
          const nextDisplay = visible ? "" : "none";
          if (container._nkDisplay !== nextDisplay) {
              container._nkDisplay = nextDisplay;
              container.style.display = nextDisplay;
          }
          container._nkPosition(tree.reset || resized || changedCanvas ? nodes.values() : tree.nodes, bounds);
          // Position new nodes while detached. Attaching first exposes every individual
          // style write to DOM observers as rows enter a virtual list.
          const place = (parent, ids) => {
              const host = parent === 0 ? container : elements.get(String(parent));
              if (!host)
                  return;
              // Moving a retained element can blur it. Leave the ordered prefix in place.
              let next = host.firstElementChild;
              for (const child of ids) {
                  const element = elements.get(String(child));
                  if (!element)
                      continue;
                  if (element === next)
                      next = next.nextElementSibling;
                  else
                      host.insertBefore(element, next);
              }
          };
          for (const [parent, ids] of tree.order || [])
              place(parent, ids);
          // An element made again for another role left its place and took its children with it.
          const childrenOf = parent => [...nodes.values()]
                                           .filter(node => node.parent === parent)
                                           .sort((a, b) => a.index - b.index || a.id - b.id)
                                           .map(node => node.id);
          for (const key of replaced) {
              const node = nodes.get(key);
              if (!node)
                  continue;
              if (!elements.get(key).isConnected)
                  place(node.parent, childrenOf(node.parent));
              place(node.id, childrenOf(node.id));
          }
          const focusElement = elements.get(String(focus));
          const previousFocus = container._nkFocusedElement;
          if (previousFocus && previousFocus !== focusElement) {
              previousFocus.removeAttribute("aria-hidden");
              previousFocus._nkSuppressFocus = true;
              previousFocus.blur();
              previousFocus._nkSuppressFocus = false;
          }
          const editor = document.getElementById("__nativekit_text_input");
          // Keep the platform editor as the keyboard target while editing.
          // Re-focusing the projected textbox would split consecutive keys
          // across the IME transaction and accessibility value routes.
          if (focusElement && focusElement._nkRole === "text_field" &&
              editor && editor._nkActive && editor._nkRoute === route &&
              document.activeElement === editor) {
              const label = focusElement.getAttribute("aria-label");
              if (label)
                  editor.setAttribute("aria-label", label);
              else
                  editor.removeAttribute("aria-label");
              editor.removeAttribute("aria-hidden");
              focusElement.setAttribute("aria-hidden", "true");
              container._nkFocusedElement = focusElement;
              return;
          }
          if (focusElement && focusElement._nkRole === "text_field")
              focusElement.removeAttribute("aria-hidden");
          // Only move DOM focus into the accessibility tree when this surface (or the document
          // body) currently owns focus; never yank focus away from unrelated host-page elements
          // such as page controls or an embedded preview IME bridge.
          const surfaceOwnsFocus = target =>
              !target || target === document.body || target === document.documentElement ||
              target === canvas || container.contains(target) ||
              (editor && target === editor && editor._nkRoute === route);
          if (focusElement && document.activeElement !== focusElement &&
              surfaceOwnsFocus(document.activeElement)) {
              const pendingFocus = focusElement;
              queueMicrotask(() => {
                  if (!pendingFocus.isConnected || container._nkFocusedElement !== pendingFocus ||
                      !surfaceOwnsFocus(document.activeElement))
                      return;
                  pendingFocus._nkSuppressFocus = true;
                  pendingFocus.focus({preventScroll: true});
                  pendingFocus._nkSuppressFocus = false;
              });
          }
          container._nkFocusedElement = focusElement || null;
      });

EM_JS(void, nk_web_clear_accessibility_tree, (double surface), {
    const id = "__nativekit_accessibility_" + String(surface);
    const container = document.getElementById(id);
    if (!container)
        return;
    if (container._nkLayout) {
        window.removeEventListener("resize", container._nkLayout);
        window.removeEventListener("scroll", container._nkLayout, true);
    }
    if (container._nkResizeObserver)
        container._nkResizeObserver.disconnect();
    if (container._nkFocusedElement) {
        container._nkFocusedElement._nkSuppressFocus = true;
        container._nkFocusedElement.blur();
        container._nkFocusedElement._nkSuppressFocus = false;
    }
    container.remove();
});

EM_JS(void, nk_web_set_accessibility_visible, (double surface, int visible), {
    const container = document.getElementById("__nativekit_accessibility_" + String(surface));
    if (container)
        container.style.display = visible ? "" : "none";
});
// clang-format on

using namespace nk::web::detail;

extern "C" EMSCRIPTEN_KEEPALIVE void
nk_web_host_accessibility_action(uint32_t route, uint32_t surface, uint32_t node, uint32_t action,
                                 const char *value, int selection_start, int selection_end,
                                 int granularity) {
    auto *state = state_for_route(route);
    if (!state || !state->callbacks.accessibility_action)
        return;
    nk::web::AccessibilityActionEvent event{};
    event.surface = static_cast<nk_handle>(surface);
    event.node = static_cast<nk_accessibility_node_id>(node);
    event.action = static_cast<nk_accessibility_action>(action);
    event.value = value;
    event.selection_start = selection_start < 0
                                ? NK_ACCESSIBILITY_TEXT_POSITION_NONE
                                : static_cast<nk_accessibility_text_position>(selection_start);
    event.selection_end = selection_end < 0
                              ? NK_ACCESSIBILITY_TEXT_POSITION_NONE
                              : static_cast<nk_accessibility_text_position>(selection_end);
    event.granularity =
        static_cast<nk_accessibility_text_granularity>(granularity < 0 ? 0 : granularity);
    state->callbacks.accessibility_action(event, state->user_data);
}

namespace nk::web {

void set_accessibility_tree(const char *selector, uint32_t route, nk_handle surface, int32_t width,
                            int32_t height, bool visible, nk_accessibility_node_id focus,
                            bool reset, const std::vector<AccessibilityNodeView> &nodes,
                            const std::vector<AccessibilityOrder> &order,
                            const std::vector<nk_accessibility_node_id> *removed,
                            const WebAccessibilityActionSpec *actions,
                            uint32_t action_count) noexcept {
    if (headless())
        return;
    nk_web_set_accessibility_tree(selector, static_cast<int>(route), static_cast<double>(surface),
                                  width, height, visible, focus, reset, nodes.data(), nodes.size(),
                                  order.data(), order.size(), removed ? removed->data() : nullptr,
                                  removed ? removed->size() : 0, actions, reset ? action_count : 0);
}

void clear_accessibility_tree(nk_handle surface) noexcept {
    if (headless())
        return;
    nk_web_clear_accessibility_tree(static_cast<double>(surface));
}

void set_accessibility_visible(nk_handle surface, bool visible) noexcept {
    if (headless())
        return;
    nk_web_set_accessibility_visible(static_cast<double>(surface), visible ? 1 : 0);
}

} // namespace nk::web
