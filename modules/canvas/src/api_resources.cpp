// Resources (paths, paints, images, graphics and mesh surfaces), display lists and font
// collections.

#include "api_internal.h"

#include "image_decode.h"
#include "render/mesh_surface_producer.h"
#include "render/canvas_renderer_internal.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

using namespace nkcanvas_api;

namespace nkcanvas_api {

nkcanvas_result allocate_resource(nkcanvas::ResourceKind kind, nkcanvas_resource *out,
                                  ResourceSlot **out_slot) {
    if (!out)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    out->id = 0;
    const uint32_t slot_limit = kind == nkcanvas::ResourceKind::RenderTarget
                                    ? nkcanvas::kFirstTransientRenderTargetSlot
                                    : UINT16_MAX;
    const uint32_t first_slot = kind == nkcanvas::ResourceKind::RenderTarget ? 1u : 0u;
    const uint32_t reusable_slots = std::min<uint32_t>(resources.size(), slot_limit);
    for (uint32_t index = first_slot; index < reusable_slots; ++index) {
        auto &entry = resources[index];
        if (entry.kind == nkcanvas::ResourceKind{}) {
            entry.kind = kind;
            entry.externally_alive = true;
            entry.display_refs = 0;
            out->id =
                nkcanvas::make_resource_id(kind, entry.generation, static_cast<uint16_t>(index + 1))
                    .value;
            *out_slot = &entry;
            return NKCANVAS_OK;
        }
    }
    if (kind == nkcanvas::ResourceKind::RenderTarget && resources.empty()) {
        resources.emplace_back(); // Slot one is reserved for the window render target.
    }
    if (resources.size() >= slot_limit)
        return NKCANVAS_ERROR_RESOURCE_LIMIT;
    resources.emplace_back();
    resources.back().kind = kind;
    resources.back().externally_alive = true;
    resources.back().display_refs = 0;
    out->id = nkcanvas::make_resource_id(kind, 1, static_cast<uint16_t>(resources.size())).value;
    *out_slot = &resources.back();
    return NKCANVAS_OK;
}

void release_resource_slot(ResourceSlot &slot) {
    if (slot.graphics_image.id) {
        nk_graphics_image_release(slot.graphics_image);
        slot.graphics_image = {};
    }
    slot.surface.reset();
    // Drop this layout from the engine it shares with its collection's other layouts.
    if (slot.kind == nkcanvas::ResourceKind::TextLayout && slot.shared_text) {
        slot.shared_text->activate_layout(0);
        slot.shared_text->release_layout(slot.text_layout_held);
        slot.shared_text->trim_layout_cache(0);
    }
    slot.shared_text.reset();
    slot.text_layout_held = 0;
    slot.text_code_word_boundaries = false;
    slot.text_glyphs = {};
    slot.scaled_text_glyphs.clear();
    slot.visible_text_glyphs.clear();
    slot.visible_line_glyphs.clear();
    slot.text_color = {1.0f, 1.0f, 1.0f, 1.0f};
    slot.text_paint_runs.clear();
    slot.row_placement_known = false;
    slot.row_placement = {};
    slot.row_raster_candidates.clear();
    slot.text_content_revision = 1;
    slot.text_width = 0.0f;
    slot.text_options = {};
    slot.fonts.clear();
    slot.font_collection.reset();
    slot.system_fallbacks = false;
    slot.path.reset();
    slot.paint_kind = nkcanvas::PreparedPaintKind::Solid;
    slot.gradient_start = {};
    slot.gradient_end = {};
    slot.gradient_stops.clear();
    slot.pixels.clear();
    slot.image_web_source = 0;
    slot.image_revision = 1;
    slot.color = {};
    slot.image_width = 0;
    slot.image_height = 0;
    slot.image_format = NKCANVAS_IMAGE_FORMAT_INVALID;
    slot.image_filter = NKCANVAS_IMAGE_FILTER_LINEAR;
    slot.externally_alive = false;
    slot.display_refs = 0;
    slot.kind = {};
    slot.generation = static_cast<uint16_t>((slot.generation % 0x0FFF) + 1);
}


bool resource_dependency_state(nkcanvas_resource handle, ResourceDependencyState &out) {
    const ResourceSlot *slot = resolve_retained(handle, nkcanvas::ResourceKind::TextLayout);
    if (!slot)
        slot = resolve_retained(handle, nkcanvas::ResourceKind::RenderTarget);
    if (!slot)
        return false;
    out = {};
    if (slot->kind == nkcanvas::ResourceKind::TextLayout) {
        if (nkcanvas::TextEngine *text = slot->text()) {
            out[0] = slot->text_content_revision;
            out[1] = text->layout_generation();
            out[2] = text->font_collection_generation();
            out[3] = text->atlas_generation_key();
            out[4] = reinterpret_cast<uintptr_t>(text);
            out[5] = slot->text_layout_held;
        }
    } else {
        out[0] = slot->graphics_image.id;
        if (slot->surface) {
            out[1] = slot->surface->retained_image().id;
            out[2] = static_cast<uint64_t>(slot->surface->generation());
        }
    }
    return true;
}

DisplayListScope::DisplayListScope() : lists_lock_(lists_mutex) {}

DisplayListScope::DisplayListScope(std::mutex &client_mutex)
    : client_lock_(client_mutex, std::defer_lock), lists_lock_(lists_mutex, std::defer_lock) {
    std::lock(client_lock_, lists_lock_);
}

bool DisplayListScope::alive(nkcanvas_display_list handle) const {
    return resolve(handle) != nullptr;
}

bool DisplayListScope::retain(nkcanvas_display_list handle) {
    DisplayListSlot *slot = resolve(handle);
    if (!slot || slot->custom_refs == std::numeric_limits<uint32_t>::max())
        return false;
    ++slot->custom_refs;
    return true;
}

void DisplayListScope::release(nkcanvas_display_list handle) {
    DisplayListSlot *slot = resolve(handle);
    if (slot && slot->custom_refs)
        --slot->custom_refs;
}

std::shared_ptr<nkcanvas::FontCollection> acquire_font_collection(nkcanvas_resource fonts) {
    std::lock_guard<std::mutex> lock(resources_mutex);
    const ResourceSlot *slot = resolve(fonts, nkcanvas::ResourceKind::FontCollection);
    if (!slot || !slot->font_collection || !slot->font_collection->valid())
        return nullptr;
    return slot->font_collection;
}
} // namespace nkcanvas_api

namespace {

nkcanvas_result ensure_mutable_font_collection(ResourceSlot &slot) {
    if (!slot.font_collection)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    // An engine without layouts is dropped, so it does not count as a user of the fonts.
    if (slot.shared_text.use_count() == 1)
        slot.shared_text.reset();
    if (slot.font_collection.use_count() == 1)
        return NKCANVAS_OK;
    {
        auto replacement = std::make_shared<nkcanvas::FontCollection>();
        if (!replacement->valid())
            return NKCANVAS_ERROR_OUT_OF_MEMORY;
        for (const auto &font : slot.fonts) {
            const bool added = font.data ? replacement->add_font_from_shared_data(
                                               font.path.c_str(), font.data, font.family)
                                         : replacement->add_font(font.path.c_str(), font.family);
            if (!added)
                return NKCANVAS_ERROR_INVALID_ARGUMENT;
        }
        if (slot.system_fallbacks && !replacement->add_system_fallbacks())
            return NKCANVAS_ERROR_INVALID_ARGUMENT;
        slot.font_collection = std::move(replacement);
        // Existing layouts keep the old engine and fonts.
        slot.shared_text.reset();
    }
    return NKCANVAS_OK;
}

bool append_path(nkcanvas::NanoVGPath &path, const std::vector<nkcanvas_path_element> &elements) {
    path.reset();
    for (const auto &element : elements) {
        const float *v = element.values;
        switch (element.verb) {
        case NKCANVAS_PATH_MOVE_TO:
            path.move_to(v[0], v[1]);
            break;
        case NKCANVAS_PATH_LINE_TO:
            path.line_to(v[0], v[1]);
            break;
        case NKCANVAS_PATH_BEZIER_TO:
            path.bezier_to(v[0], v[1], v[2], v[3], v[4], v[5]);
            break;
        case NKCANVAS_PATH_QUADRATIC_TO:
            path.quad_to(v[0], v[1], v[2], v[3]);
            break;
        case NKCANVAS_PATH_ARC_TO:
            path.arc_to(v[0], v[1], v[2], v[3], v[4]);
            break;
        case NKCANVAS_PATH_CLOSE:
            path.close();
            break;
        default:
            break;
        }
    }
    return !path.empty();
}

bool retain_display_resource(nkcanvas::ResourceId id) {
    const auto kind = static_cast<nkcanvas::ResourceKind>(id.value >> 28);
    auto *slot = resolve(nkcanvas_resource{id.value}, kind);
    if (!slot)
        return false;
    ++slot->display_refs;
    return true;
}

void release_display_resource(nkcanvas::ResourceId id) {
    const auto kind = static_cast<nkcanvas::ResourceKind>(id.value >> 28);
    auto *slot = resolve_retained(nkcanvas_resource{id.value}, kind);
    if (!slot || !slot->display_refs)
        return;
    --slot->display_refs;
    if (!slot->externally_alive && !slot->display_refs)
        release_resource_slot(*slot);
}

void release_display_resources(DisplayListSlot &list) {
    for (const auto id : list.resources)
        release_display_resource(id);
    list.resources.clear();
}

bool collect_display_resources(const uint8_t *data, size_t size,
                               std::vector<nkcanvas::ResourceId> &out) {
    size_t offset = 0;
    while (offset < size) {
        nkcanvas::CommandHeader header{};
        std::memcpy(&header, data + offset, sizeof(header));
        const auto append = [&](nkcanvas::ResourceId id) {
            const auto found =
                std::find_if(out.begin(), out.end(),
                             [id](nkcanvas::ResourceId value) { return value.value == id.value; });
            if (found == out.end())
                out.push_back(id);
        };
        switch (header.opcode) {
        case nkcanvas::CommandOpcode::SetPaint:
            append(reinterpret_cast<const nkcanvas::SetPaintCommand *>(data + offset)->paint);
            break;
        case nkcanvas::CommandOpcode::DrawPath:
            append(
                reinterpret_cast<const nkcanvas::DrawResourceCommand *>(data + offset)->resource);
            break;
        case nkcanvas::CommandOpcode::StrokePath:
            append(reinterpret_cast<const nkcanvas::StrokePathCommand *>(data + offset)->path);
            break;
        case nkcanvas::CommandOpcode::DrawImage:
        case nkcanvas::CommandOpcode::DrawTextLayout:
        case nkcanvas::CommandOpcode::DrawRenderTarget:
            append(reinterpret_cast<const nkcanvas::DrawRectResourceCommand *>(data + offset)
                       ->resource);
            break;
        case nkcanvas::CommandOpcode::BeginLayer: {
            const auto *layer =
                reinterpret_cast<const nkcanvas::BeginLayerCommand *>(data + offset);
            if (header.version == nkcanvas::kLayerCommandVersion &&
                header.size >= sizeof(nkcanvas::BeginLayerCommand) &&
                layer->mask.kind == nkcanvas::MaskKind::Image)
                append(layer->mask.image);
            break;
        }
        default:
            break;
        }
        offset += header.size;
    }
    return true;
}

} // namespace

extern "C" nkcanvas_result nkcanvas_display_list_create(nkcanvas_display_list *out_list) {
    if (!out_list)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    nkcanvas::register_display_list_renderer_hooks();
    nkcanvas::register_compositor_compile_hook();
    std::lock_guard<std::mutex> lock(lists_mutex);
    {
        for (uint32_t index = 0; index < lists.size(); ++index) {
            auto &slot = lists[index];
            if (!slot.list) {
                slot.list = std::make_unique<nkcanvas::DisplayList>();
                out_list->id = make_handle(slot.generation, static_cast<uint16_t>(index + 1));
                return NKCANVAS_OK;
            }
        }
        if (lists.size() >= UINT16_MAX)
            return NKCANVAS_ERROR_OUT_OF_MEMORY;
        lists.push_back({std::make_unique<nkcanvas::DisplayList>(), {}, 0, 1});
        out_list->id = make_handle(1, static_cast<uint16_t>(lists.size()));
        return NKCANVAS_OK;
    }
}

extern "C" nkcanvas_result nkcanvas_display_list_destroy(nkcanvas_display_list list) {
    std::scoped_lock lock(lists_mutex, resources_mutex);
    auto *slot = resolve(list);
    if (!slot)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    if (slot->custom_refs)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    release_display_resources(*slot);
    slot->list.reset();
    if (++slot->generation == 0)
        slot->generation = 1;
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_display_list_reset(nkcanvas_display_list list) {
    std::scoped_lock lock(lists_mutex, resources_mutex);
    auto *slot = resolve(list);
    if (!slot)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    release_display_resources(*slot);
    slot->list->reset();
    slot->content_hash = 0;
    if (++slot->revision == 0)
        slot->revision = 1;
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_display_list_submit(nkcanvas_display_list list,
                                                        const uint8_t *commands,
                                                        uint32_t command_bytes) {
    if (!nkcanvas::validate_display_list(commands, command_bytes))
        return NKCANVAS_ERROR_INVALID_TRANSACTION;
    std::scoped_lock lock(lists_mutex, resources_mutex);
    auto *slot = resolve(list);
    if (!slot)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    std::vector<nkcanvas::ResourceId> retained;
    collect_display_resources(commands, command_bytes, retained);
    size_t retained_count = 0;
    for (const auto id : retained) {
        if (retain_display_resource(id)) {
            ++retained_count;
            continue;
        }
        for (size_t index = 0; index < retained_count; ++index)
            release_display_resource(retained[index]);
        return NKCANVAS_ERROR_INVALID_HANDLE;
    }
    if (!slot->list->assign_validated(commands, command_bytes)) {
        for (const auto id : retained)
            release_display_resource(id);
        return NKCANVAS_ERROR_OUT_OF_MEMORY;
    }
    release_display_resources(*slot);
    slot->resources = std::move(retained);
    {
        uint64_t hash = UINT64_C(1469598103934665603) ^ command_bytes;
        size_t offset = 0;
        for (; offset + sizeof(uint64_t) <= command_bytes; offset += sizeof(uint64_t)) {
            uint64_t word = 0;
            std::memcpy(&word, commands + offset, sizeof(word));
            hash = (hash ^ word) * UINT64_C(1099511628211);
            hash ^= hash >> 29;
        }
        for (; offset < command_bytes; ++offset)
            hash = (hash ^ commands[offset]) * UINT64_C(1099511628211);
        slot->content_hash = hash;
    }
    if (++slot->revision == 0)
        slot->revision = 1;
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_display_list_get_info(nkcanvas_display_list list,
                                                          nkcanvas_transaction_info *out_info) {
    if (!out_info)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(lists_mutex);
    auto *slot = resolve(list);
    if (!slot)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    *out_info = {sizeof(*out_info), NKCANVAS_API_VERSION, static_cast<uint32_t>(slot->list->size()),
                 slot->list->command_count()};
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_font_collection_create(nkcanvas_resource *out_fonts) {
    std::lock_guard<std::mutex> lock(resources_mutex);
    ResourceSlot *slot = nullptr;
    const auto result = allocate_resource(nkcanvas::ResourceKind::FontCollection, out_fonts, &slot);
    if (result != NKCANVAS_OK)
        return result;
    slot->font_collection = std::make_shared<nkcanvas::FontCollection>();
    if (!slot->font_collection->valid()) {
        release_resource_slot(*slot);
        out_fonts->id = 0;
        return NKCANVAS_ERROR_OUT_OF_MEMORY;
    }
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_font_collection_add(nkcanvas_resource fonts, const char *path,
                                                        nkcanvas_font_family family) {
    if (!path || !*path ||
        (family != NKCANVAS_FONT_FAMILY_DEFAULT && family != NKCANVAS_FONT_FAMILY_EMOJI &&
         family != NKCANVAS_FONT_FAMILY_MONOSPACE))
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(resources_mutex);
    auto *slot = resolve(fonts, nkcanvas::ResourceKind::FontCollection);
    if (!slot || !slot->font_collection)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    const auto mutable_result = ensure_mutable_font_collection(*slot);
    if (mutable_result != NKCANVAS_OK)
        return mutable_result;
    {
        slot->fonts.push_back(
            {path, family == NKCANVAS_FONT_FAMILY_MONOSPACE ? nkcanvas::FontFamily::Monospace
                   : family == NKCANVAS_FONT_FAMILY_EMOJI   ? nkcanvas::FontFamily::Emoji
                                                            : nkcanvas::FontFamily::Default});
        const auto &entry = slot->fonts.back();
        if (!slot->font_collection->add_font(entry.path.c_str(), entry.family)) {
            slot->fonts.pop_back();
            return NKCANVAS_ERROR_INVALID_ARGUMENT;
        }
    }
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_font_collection_add_data(nkcanvas_resource fonts,
                                                             const char *name,
                                                             const uint8_t *font_data,
                                                             uint32_t font_bytes,
                                                             nkcanvas_font_family family) {
    if (!name || !*name || !font_data || !font_bytes ||
        (family != NKCANVAS_FONT_FAMILY_DEFAULT && family != NKCANVAS_FONT_FAMILY_EMOJI &&
         family != NKCANVAS_FONT_FAMILY_MONOSPACE))
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(resources_mutex);
    auto *slot = resolve(fonts, nkcanvas::ResourceKind::FontCollection);
    if (!slot || !slot->font_collection)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    const auto mutable_result = ensure_mutable_font_collection(*slot);
    if (mutable_result != NKCANVAS_OK)
        return mutable_result;
    {
        auto data = std::make_shared<std::vector<uint8_t>>(font_data, font_data + font_bytes);
        slot->fonts.push_back(
            {name,
             family == NKCANVAS_FONT_FAMILY_MONOSPACE ? nkcanvas::FontFamily::Monospace
             : family == NKCANVAS_FONT_FAMILY_EMOJI   ? nkcanvas::FontFamily::Emoji
                                                      : nkcanvas::FontFamily::Default,
             std::move(data)});
        const auto &entry = slot->fonts.back();
        if (!slot->font_collection->add_font_from_shared_data(entry.path.c_str(), entry.data,
                                                              entry.family)) {
            slot->fonts.pop_back();
            return NKCANVAS_ERROR_INVALID_ARGUMENT;
        }
    }
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_font_collection_add_default_fonts(nkcanvas_resource fonts) {
#if defined(__EMSCRIPTEN__)
#if defined(NKCANVAS_EMBED_DEFAULT_FONT)
    return nkcanvas_font_collection_add(fonts, "/ui/fonts/IBMPlexSans-Regular.ttf",
                                        NKCANVAS_FONT_FAMILY_DEFAULT);
#elif defined(NKCANVAS_WEB_CANVAS_TEXT)
    std::lock_guard<std::mutex> lock(resources_mutex);
    auto *slot = resolve(fonts, nkcanvas::ResourceKind::FontCollection);
    if (!slot || !slot->font_collection)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    slot->system_fallbacks = true;
    return NKCANVAS_OK;
#else
    (void)fonts;
    return NKCANVAS_OK;
#endif
#else
    std::lock_guard<std::mutex> lock(resources_mutex);
    auto *slot = resolve(fonts, nkcanvas::ResourceKind::FontCollection);
    if (!slot || !slot->font_collection)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    const auto mutable_result = ensure_mutable_font_collection(*slot);
    if (mutable_result != NKCANVAS_OK)
        return mutable_result;
    if (!slot->font_collection->add_system_fallbacks())
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    slot->system_fallbacks = true;
    return NKCANVAS_OK;
#endif
}

extern "C" nkcanvas_result nkcanvas_resource_destroy(nkcanvas_resource resource) {
    std::lock_guard<std::mutex> lock(resources_mutex);
    const uint16_t slot_index = static_cast<uint16_t>(resource.id);
    const uint16_t generation = static_cast<uint16_t>((resource.id >> 16) & 0x0FFF);
    if (!slot_index || slot_index > resources.size())
        return NKCANVAS_ERROR_INVALID_HANDLE;
    auto &slot = resources[slot_index - 1];
    if (slot.kind == nkcanvas::ResourceKind{} || slot.generation != generation ||
        !slot.externally_alive)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    slot.externally_alive = false;
    if (!slot.display_refs)
        release_resource_slot(slot);
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_path_create(const nkcanvas_path_element *elements,
                                                uint32_t count, nkcanvas_resource *out_path) {
    if (!elements || !count || !out_path)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    bool has_geometry = false;
    for (uint32_t index = 0; index < count; ++index) {
        const auto &element = elements[index];
        uint32_t value_count = 0;
        switch (element.verb) {
        case NKCANVAS_PATH_MOVE_TO:
        case NKCANVAS_PATH_LINE_TO:
            value_count = 2;
            has_geometry = true;
            break;
        case NKCANVAS_PATH_BEZIER_TO:
            value_count = 6;
            has_geometry = true;
            break;
        case NKCANVAS_PATH_QUADRATIC_TO:
            value_count = 4;
            has_geometry = true;
            break;
        case NKCANVAS_PATH_ARC_TO:
            value_count = 5;
            has_geometry = true;
            break;
        case NKCANVAS_PATH_CLOSE:
            break;
        default:
            return NKCANVAS_ERROR_INVALID_ARGUMENT;
        }
        for (uint32_t value = 0; value < value_count; ++value)
            if (!std::isfinite(element.values[value]))
                return NKCANVAS_ERROR_INVALID_ARGUMENT;
    }
    if (!has_geometry)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(resources_mutex);
    ResourceSlot *slot = nullptr;
    const auto result = allocate_resource(nkcanvas::ResourceKind::Path, out_path, &slot);
    if (result != NKCANVAS_OK)
        return result;
    {
        auto path = std::make_unique<nkcanvas::NanoVGPath>();
        if (!path->valid() ||
            !append_path(*path, std::vector<nkcanvas_path_element>(elements, elements + count))) {
            release_resource_slot(*slot);
            out_path->id = 0;
            return NKCANVAS_ERROR_OUT_OF_MEMORY;
        }
        slot->path = std::move(path);
    }
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_paint_create_solid(nkcanvas_color color,
                                                       nkcanvas_resource *out_paint) {
    if (!out_paint || !std::isfinite(color.red) || !std::isfinite(color.green) ||
        !std::isfinite(color.blue) || !std::isfinite(color.alpha))
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(resources_mutex);
    ResourceSlot *slot = nullptr;
    const auto result = allocate_resource(nkcanvas::ResourceKind::Paint, out_paint, &slot);
    if (result == NKCANVAS_OK)
        slot->color = color;
    return result;
}

extern "C" nkcanvas_result
nkcanvas_paint_create_linear_gradient(float start_x, float start_y, float end_x, float end_y,
                                      const nkcanvas_gradient_stop *stops, uint32_t stop_count,
                                      nkcanvas_resource *out_paint) {
    if (!out_paint || !stops || stop_count < 2 || stop_count > NKCANVAS_GRADIENT_MAX_STOPS ||
        !std::isfinite(start_x) || !std::isfinite(start_y) || !std::isfinite(end_x) ||
        !std::isfinite(end_y))
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    const float delta_x = end_x - start_x;
    const float delta_y = end_y - start_y;
    if (!std::isfinite(delta_x) || !std::isfinite(delta_y) || (delta_x == 0.0f && delta_y == 0.0f))
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    float previous_offset = -1.0f;
    for (uint32_t index = 0; index < stop_count; ++index) {
        const auto &stop = stops[index];
        if (!std::isfinite(stop.offset) || stop.offset < 0.0f || stop.offset > 1.0f ||
            stop.offset <= previous_offset || !std::isfinite(stop.color.red) ||
            !std::isfinite(stop.color.green) || !std::isfinite(stop.color.blue) ||
            !std::isfinite(stop.color.alpha) || stop.color.red < 0.0f || stop.color.red > 1.0f ||
            stop.color.green < 0.0f || stop.color.green > 1.0f || stop.color.blue < 0.0f ||
            stop.color.blue > 1.0f || stop.color.alpha < 0.0f || stop.color.alpha > 1.0f)
            return NKCANVAS_ERROR_INVALID_ARGUMENT;
        previous_offset = stop.offset;
    }

    std::lock_guard<std::mutex> lock(resources_mutex);
    ResourceSlot *slot = nullptr;
    const auto result = allocate_resource(nkcanvas::ResourceKind::Paint, out_paint, &slot);
    if (result != NKCANVAS_OK)
        return result;
    {
        slot->paint_kind = nkcanvas::PreparedPaintKind::LinearGradient;
        slot->gradient_start = {start_x, start_y};
        slot->gradient_end = {end_x, end_y};
        slot->gradient_stops.assign(stops, stops + stop_count);
    }
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_image_create(uint32_t width, uint32_t height,
                                                 nkcanvas_image_format format,
                                                 const uint8_t *pixels, uint32_t pixel_bytes,
                                                 nkcanvas_resource *out_image) {
    return nkcanvas_image_create_filtered(width, height, format, pixels, pixel_bytes,
                                          NKCANVAS_IMAGE_FILTER_LINEAR, out_image);
}

extern "C" nkcanvas_result
nkcanvas_image_create_filtered(uint32_t width, uint32_t height, nkcanvas_image_format format,
                               const uint8_t *pixels, uint32_t pixel_bytes,
                               nkcanvas_image_filter filter, nkcanvas_resource *out_image) {
    const uint32_t bytes_per_pixel = format == NKCANVAS_IMAGE_R8      ? 1
                                     : format == NKCANVAS_IMAGE_RGBA8 ? 4
                                                                      : 0;
    const uint64_t required = static_cast<uint64_t>(width) * height * bytes_per_pixel;
    if (!out_image || !pixels || !width || !height || !bytes_per_pixel || required != pixel_bytes ||
        required > UINT32_MAX ||
        (filter != NKCANVAS_IMAGE_FILTER_LINEAR && filter != NKCANVAS_IMAGE_FILTER_NEAREST))
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(resources_mutex);
    ResourceSlot *slot = nullptr;
    const auto result = allocate_resource(nkcanvas::ResourceKind::Image, out_image, &slot);
    if (result != NKCANVAS_OK)
        return result;
    slot->pixels.assign(pixels, pixels + pixel_bytes);
    slot->image_width = width;
    slot->image_height = height;
    slot->image_format = format;
    slot->image_filter = filter;
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_image_create_web_source(uint32_t width, uint32_t height,
                                                            uint32_t source,
                                                            nkcanvas_resource *out_image) {
    if (!out_image || !width || !height || !source)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    out_image->id = 0;
#if defined(__EMSCRIPTEN__)
    std::lock_guard<std::mutex> lock(resources_mutex);
    ResourceSlot *slot = nullptr;
    const auto result = allocate_resource(nkcanvas::ResourceKind::Image, out_image, &slot);
    if (result != NKCANVAS_OK)
        return result;
    slot->image_width = width;
    slot->image_height = height;
    slot->image_format = NKCANVAS_IMAGE_RGBA8;
    slot->image_filter = NKCANVAS_IMAGE_FILTER_LINEAR;
    slot->image_web_source = source;
    return NKCANVAS_OK;
#else
    return NKCANVAS_ERROR_INVALID_ARGUMENT;
#endif
}

extern "C" nkcanvas_result nkcanvas_image_invalidate(nkcanvas_resource image) {
    std::lock_guard<std::mutex> lock(resources_mutex);
    auto *slot = resolve_retained(image, nkcanvas::ResourceKind::Image);
    if (!slot || !slot->externally_alive)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    if (!slot->image_web_source)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    ++slot->image_revision;
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_image_load_file(const char *path, nkcanvas_image_filter filter,
                                                    uint32_t *out_width, uint32_t *out_height,
                                                    nkcanvas_resource *out_image) {
    if (!path || !*path || !out_width || !out_height || !out_image ||
        (filter != NKCANVAS_IMAGE_FILTER_LINEAR && filter != NKCANVAS_IMAGE_FILTER_NEAREST))
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    *out_width = 0;
    *out_height = 0;
    out_image->id = 0;
    nkcanvas::DecodedImage decoded;
    if (!nkcanvas::default_image_decoder().decode_file(path, decoded))
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    if (decoded.rgba8.size() > UINT32_MAX)
        return NKCANVAS_ERROR_OUT_OF_MEMORY;
    const nkcanvas_result result = nkcanvas_image_create_filtered(
        decoded.width, decoded.height, NKCANVAS_IMAGE_RGBA8, decoded.rgba8.data(),
        static_cast<uint32_t>(decoded.rgba8.size()), filter, out_image);
    if (result == NKCANVAS_OK) {
        *out_width = decoded.width;
        *out_height = decoded.height;
    }
    return result;
}

extern "C" nkcanvas_result nkcanvas_image_load_memory(const uint8_t *data, uint32_t data_size,
                                                      nkcanvas_image_filter filter,
                                                      uint32_t *out_width, uint32_t *out_height,
                                                      nkcanvas_resource *out_image) {
    if (!data || !data_size || !out_width || !out_height || !out_image ||
        (filter != NKCANVAS_IMAGE_FILTER_LINEAR && filter != NKCANVAS_IMAGE_FILTER_NEAREST))
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    *out_width = 0;
    *out_height = 0;
    out_image->id = 0;
    nkcanvas::DecodedImage decoded;
    if (!nkcanvas::default_image_decoder().decode_memory(data, data_size, decoded))
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    if (decoded.rgba8.size() > UINT32_MAX)
        return NKCANVAS_ERROR_OUT_OF_MEMORY;
    const nkcanvas_result result = nkcanvas_image_create_filtered(
        decoded.width, decoded.height, NKCANVAS_IMAGE_RGBA8, decoded.rgba8.data(),
        static_cast<uint32_t>(decoded.rgba8.size()), filter, out_image);
    if (result == NKCANVAS_OK) {
        *out_width = decoded.width;
        *out_height = decoded.height;
    }
    return result;
}

extern "C" nkcanvas_result nkcanvas_graphics_surface_create(nk_graphics_image image,
                                                            nkcanvas_resource *out_surface) {
    if (!out_surface || !image.id)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    out_surface->id = 0;
    nk_graphics_image_info info{};
    info.struct_size = sizeof(info);
    if (nk_graphics_image_get_info(image, &info) != NK_OK || !info.device.id || info.width <= 0 ||
        info.height <= 0)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    if (nk_graphics_image_retain(image) != NK_OK)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    std::lock_guard<std::mutex> lock(resources_mutex);
    ResourceSlot *slot = nullptr;
    const auto result = allocate_resource(nkcanvas::ResourceKind::RenderTarget, out_surface, &slot);
    if (result != NKCANVAS_OK) {
        nk_graphics_image_release(image);
        return result;
    }
    slot->graphics_image = image;
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result
nkcanvas_mesh_surface_create(const float *positions, uint32_t position_count,
                             const uint32_t *colors, uint32_t color_count, const uint32_t *indices,
                             uint32_t index_count, nkcanvas_resource *out_surface) {
    if (!out_surface)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    out_surface->id = 0;
    if (!positions || !colors || !indices || position_count == 0 || position_count % 3 != 0 ||
        color_count != position_count / 3 || index_count == 0 || index_count % 3 != 0)
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    auto data = std::make_shared<nkcanvas::MeshSurfaceData>();
    data->vertices.reserve(color_count);
    for (uint32_t vertex = 0; vertex < color_count; ++vertex) {
        const float *position = positions + vertex * 3;
        if (!std::isfinite(position[0]) || !std::isfinite(position[1]) ||
            !std::isfinite(position[2]))
            return NKCANVAS_ERROR_INVALID_ARGUMENT;
        const uint32_t color = colors[vertex];
        data->vertices.push_back({position[0], position[1], position[2],
                                  static_cast<uint8_t>(color >> 24),
                                  static_cast<uint8_t>(color >> 16),
                                  static_cast<uint8_t>(color >> 8), static_cast<uint8_t>(color)});
    }
    data->indices.assign(indices, indices + index_count);
    for (const uint32_t index : data->indices)
        if (index >= color_count)
            return NKCANVAS_ERROR_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> lock(resources_mutex);
    ResourceSlot *slot = nullptr;
    const nkcanvas_result allocated =
        allocate_resource(nkcanvas::ResourceKind::RenderTarget, out_surface, &slot);
    if (allocated != NKCANVAS_OK)
        return allocated;
    nkcanvas::register_surface_mesh_renderer_hooks();
    slot->surface = std::make_shared<nkcanvas::MeshSurfaceProducer>(std::move(data));
    return NKCANVAS_OK;
}

extern "C" nkcanvas_result nkcanvas_mesh_surface_set_view(nkcanvas_resource surface,
                                                          const float *model_view,
                                                          uint32_t model_view_count,
                                                          float vertical_field_of_view,
                                                          float near_plane, float far_plane) {
    if (!model_view || model_view_count != 16 || !(vertical_field_of_view > 0.0f) ||
        !(vertical_field_of_view < 3.14159265f) || !(near_plane > 0.0f) ||
        !(far_plane > near_plane) || !std::isfinite(far_plane))
        return NKCANVAS_ERROR_INVALID_ARGUMENT;
    nkcanvas::MeshSurfaceView view;
    for (uint32_t index = 0; index < 16; ++index) {
        if (!std::isfinite(model_view[index]))
            return NKCANVAS_ERROR_INVALID_ARGUMENT;
        view.model_view[index] = model_view[index];
    }
    view.vertical_field_of_view = vertical_field_of_view;
    view.near_plane = near_plane;
    view.far_plane = far_plane;
    std::lock_guard<std::mutex> lock(resources_mutex);
    auto *slot = resolve(surface, nkcanvas::ResourceKind::RenderTarget);
    auto *mesh = (slot && slot->surface && slot->surface->is_mesh_surface())
                     ? static_cast<nkcanvas::MeshSurfaceProducer *>(slot->surface.get())
                     : nullptr;
    if (!mesh)
        return NKCANVAS_ERROR_INVALID_HANDLE;
    mesh->set_view(view);
    return NKCANVAS_OK;
}
