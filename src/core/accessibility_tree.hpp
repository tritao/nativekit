#pragma once

#include "nativekit_accessibility.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace nk::core {

/* Every NK_ACCESSIBILITY_NODE_* flag; a node with another is rejected. */
constexpr nk_accessibility_node_flags accessibility_node_flags =
    NK_ACCESSIBILITY_NODE_RELATIVE_BOUNDS | NK_ACCESSIBILITY_NODE_CLIPS_HORIZONTALLY |
    NK_ACCESSIBILITY_NODE_CLIPS_VERTICALLY;

/* Every nk_accessibility_states bit; a node with another is rejected. */
constexpr nk_accessibility_states accessibility_states =
    NK_ACCESSIBILITY_FOCUSABLE | NK_ACCESSIBILITY_FOCUSED | NK_ACCESSIBILITY_SELECTED |
    NK_ACCESSIBILITY_CHECKED | NK_ACCESSIBILITY_DISABLED | NK_ACCESSIBILITY_READ_ONLY |
    NK_ACCESSIBILITY_MULTILINE | NK_ACCESSIBILITY_PASSWORD | NK_ACCESSIBILITY_EXPANDED |
    NK_ACCESSIBILITY_MODAL | NK_ACCESSIBILITY_REQUIRED | NK_ACCESSIBILITY_INVALID |
    NK_ACCESSIBILITY_BUSY | NK_ACCESSIBILITY_HAS_POPUP;

/* Every nk_accessibility_actions bit; a node with another is rejected. */
constexpr nk_accessibility_actions accessibility_actions =
    NK_ACCESSIBILITY_CAN_ACTIVATE | NK_ACCESSIBILITY_CAN_FOCUS | NK_ACCESSIBILITY_CAN_SET_VALUE |
    NK_ACCESSIBILITY_CAN_SET_SELECTION | NK_ACCESSIBILITY_CAN_INCREMENT |
    NK_ACCESSIBILITY_CAN_DECREMENT | NK_ACCESSIBILITY_CAN_SCROLL_FORWARD |
    NK_ACCESSIBILITY_CAN_SCROLL_BACKWARD | NK_ACCESSIBILITY_CAN_MOVE_NEXT |
    NK_ACCESSIBILITY_CAN_MOVE_PREVIOUS | NK_ACCESSIBILITY_CAN_TOGGLE | NK_ACCESSIBILITY_CAN_SELECT |
    NK_ACCESSIBILITY_CAN_DESELECT | NK_ACCESSIBILITY_CAN_EXPAND | NK_ACCESSIBILITY_CAN_COLLAPSE |
    NK_ACCESSIBILITY_CAN_DISMISS | NK_ACCESSIBILITY_CAN_SHOW_CONTEXT_MENU |
    NK_ACCESSIBILITY_CAN_SCROLL_INTO_VIEW;

/* Whether `node`'s clip rectangle is one a node may give: finite, without negative size. */
inline bool accessibility_clip_valid(const nk_accessibility_node &node) {
    return std::isfinite(node.clip_x) && std::isfinite(node.clip_y) &&
           std::isfinite(node.clip_width) && std::isfinite(node.clip_height) &&
           node.clip_width >= 0 && node.clip_height >= 0;
}

/* A rectangle in surface-local logical pixels. */
struct AccessibilityRect {
    float x = 0, y = 0, width = 0, height = 0;
};

/*
 * The surface-local origin of the space `node`'s x, y and text ranges are given in: the surface's,
 * or with NK_ACCESSIBILITY_NODE_RELATIVE_BOUNDS its parent's top-left corner, found the same way.
 * `Nodes` maps ids to nodes with `parent`, `flags`, `x` and `y`.
 */
template <typename Nodes, typename Node>
AccessibilityRect accessibility_space(const Nodes &nodes, const Node &node) {
    AccessibilityRect origin;
    for (const Node *at = &node; at->flags & NK_ACCESSIBILITY_NODE_RELATIVE_BOUNDS;) {
        const auto parent = nodes.find(at->parent);
        if (parent == nodes.end())
            break;
        at = &parent->second;
        origin.x += at->x;
        origin.y += at->y;
    }
    return origin;
}

/*
 * Where `id` is on the surface: its bounds placed in their space (`accessibility_space`) and
 * clipped, on the axes each clips, by its own clip rectangle and those of the ancestors its bounds
 * are relative through, with no size left when it is clipped away. Resolved when asked, so a node
 * keeps its record while an ancestor moves; the cost is the node's depth.
 */
template <typename Nodes>
AccessibilityRect accessibility_bounds(const Nodes &nodes, nk_accessibility_node_id id) {
    const auto found = nodes.find(id);
    if (found == nodes.end())
        return {};
    const auto &node = found->second;
    const AccessibilityRect space = accessibility_space(nodes, node);
    constexpr float infinity = std::numeric_limits<float>::infinity();
    float left = -infinity, top = -infinity, right = infinity, bottom = infinity;
    const auto clip_to = [&](const auto &at, const AccessibilityRect &origin) {
        if (at.flags & NK_ACCESSIBILITY_NODE_CLIPS_HORIZONTALLY) {
            left = std::max(left, origin.x + at.x + at.clip_x);
            right = std::min(right, origin.x + at.x + at.clip_x + at.clip_width);
        }
        if (at.flags & NK_ACCESSIBILITY_NODE_CLIPS_VERTICALLY) {
            top = std::max(top, origin.y + at.y + at.clip_y);
            bottom = std::min(bottom, origin.y + at.y + at.clip_y + at.clip_height);
        }
    };
    clip_to(node, space);
    for (const auto *at = &node; at->flags & NK_ACCESSIBILITY_NODE_RELATIVE_BOUNDS;) {
        const auto parent = nodes.find(at->parent);
        if (parent == nodes.end())
            break;
        at = &parent->second;
        clip_to(*at, accessibility_space(nodes, *at));
    }
    AccessibilityRect result;
    result.x = std::max(space.x + node.x, left);
    result.y = std::max(space.y + node.y, top);
    result.width = std::max(0.0f, std::min(space.x + node.x + node.width, right) - result.x);
    result.height = std::max(0.0f, std::min(space.y + node.y + node.height, bottom) - result.y);
    return result;
}

/*
 * The platform-neutral half of a custom surface's accessibility tree: its nodes by id and each
 * parent's children in child_index order, changed in place by updates. A backend keeps one per
 * surface and mirrors into its platform objects only what an update changed, so an update costs
 * what it changes, not the size of the tree.
 *
 * `Node` has `id`, `parent`, `child_index`, `flags`, its bounds `x`, `y`, `width` and `height`
 * and its clip rectangle `clip_x`, `clip_y`, `clip_width` and `clip_height`,
 * as given (see `bounds` for where they are on the surface), and may have `text_ranges`, which are
 * set apart from updates and so are kept when an update sets the node again. `nodes` is read freely
 * and a node's other fields may be changed in place; its place in the tree changes only through
 * `apply` and `clear`.
 */
template <typename Node> class AccessibilityTree {
    template <typename T, typename = void> struct has_text_ranges : std::false_type {};
    template <typename T>
    struct has_text_ranges<T, std::void_t<decltype(std::declval<T &>().text_ranges)>>
        : std::true_type {};

  public:
    using Id = nk_accessibility_node_id;

    /*
     * What an update is checked against before anything changes: the tree, less the subtrees the
     * update removes, with the parents of the nodes it sets so far. A rejected update so leaves the
     * tree as it was, without the tree being copied first.
     */
    class Check {
      public:
        explicit Check(const AccessibilityTree &tree) : tree_(tree) {}

        bool exists(Id id) const {
            return set_parents_.count(id) || (tree_.nodes.count(id) && !removed_.count(id));
        }

        /* Removes the subtree under `id`; false when `id` is not in the tree or already removed. */
        bool remove(Id id) {
            if (!id || !tree_.nodes.count(id) || removed_.count(id))
                return false;
            std::vector<Id> pending{id};
            while (!pending.empty()) {
                const auto next = pending.back();
                pending.pop_back();
                if (!removed_.insert(next).second)
                    continue;
                const auto &children = tree_.children(next);
                pending.insert(pending.end(), children.begin(), children.end());
            }
            return true;
        }

        /* Whether node `id` may hang from `parent`: the parent exists and is neither the node nor
         * below it. */
        bool may_attach(Id id, Id parent) const {
            if (parent == NK_ACCESSIBILITY_ROOT)
                return true;
            if (!exists(parent))
                return false;
            const std::size_t bound = tree_.nodes.size() + set_parents_.size();
            auto ancestor = parent;
            for (std::size_t depth = 0; ancestor != NK_ACCESSIBILITY_ROOT; ++depth) {
                if (ancestor == id || depth > bound)
                    return false;
                if (!parent_of(ancestor, ancestor))
                    break;
            }
            return true;
        }

        /* Records that the update sets `id` under `parent`, for the nodes checked after it. */
        void set(Id id, Id parent) { set_parents_[id] = parent; }

        const std::unordered_set<Id> &removed() const { return removed_; }

      private:
        bool parent_of(Id id, Id &out) const {
            if (const auto set = set_parents_.find(id); set != set_parents_.end()) {
                out = set->second;
                return true;
            }
            if (removed_.count(id))
                return false;
            const auto found = tree_.nodes.find(id);
            if (found == tree_.nodes.end())
                return false;
            out = found->second.parent;
            return true;
        }

        const AccessibilityTree &tree_;
        std::unordered_set<Id> removed_;
        std::unordered_map<Id, Id> set_parents_;
    };

    /* What an applied update changed, for a backend to mirror. */
    struct Change {
        /* Every node removed, subtrees included. */
        std::vector<Id> removed;
        /* The nodes new to the tree, in update order. */
        std::vector<Id> added;
        /* The nodes that were in the tree and were set again, in update order. */
        std::vector<Id> updated;
        /* The parents whose children changed, NK_ACCESSIBILITY_ROOT for the top level; their
         * children are sorted. */
        std::vector<Id> reordered;
    };

    std::unordered_map<Id, Node> nodes;

    /* `parent`'s children in child_index order, NK_ACCESSIBILITY_ROOT for the top level. */
    const std::vector<Id> &children(Id parent) const {
        static const std::vector<Id> none;
        const auto found = children_.find(parent);
        return found == children_.end() ? none : found->second;
    }

    /* Applies a checked update: removes `removed`, then sets `set_nodes` in order, each keeping its
     * text ranges. */
    Change apply(const std::unordered_set<Id> &removed, std::vector<Node> &set_nodes) {
        Change change;
        std::unordered_set<Id> reordered;
        for (const auto id : removed) {
            const auto found = nodes.find(id);
            if (found == nodes.end())
                continue;
            if (const auto parent = found->second.parent; !removed.count(parent)) {
                detach(parent, id);
                reordered.insert(parent);
            }
            nodes.erase(found);
            children_.erase(id);
            change.removed.push_back(id);
        }
        for (auto &node : set_nodes) {
            const auto id = node.id;
            const auto old = nodes.find(id);
            if (old == nodes.end()) {
                children_[node.parent].push_back(id);
                reordered.insert(node.parent);
                nodes.emplace(id, std::move(node));
                change.added.push_back(id);
                continue;
            }
            if constexpr (has_text_ranges<Node>::value)
                node.text_ranges = std::move(old->second.text_ranges);
            if (old->second.parent != node.parent || old->second.child_index != node.child_index) {
                detach(old->second.parent, id);
                reordered.insert(old->second.parent);
                children_[node.parent].push_back(id);
                reordered.insert(node.parent);
            }
            old->second = std::move(node);
            change.updated.push_back(id);
        }
        for (const auto parent : reordered) {
            if (parent != NK_ACCESSIBILITY_ROOT && !nodes.count(parent))
                continue;
            if (const auto found = children_.find(parent); found != children_.end())
                std::sort(found->second.begin(), found->second.end(), [&](Id left, Id right) {
                    const auto a = nodes.at(left).child_index, b = nodes.at(right).child_index;
                    return a == b ? left < right : a < b;
                });
            change.reordered.push_back(parent);
        }
        return change;
    }

    void clear() {
        nodes.clear();
        children_.clear();
    }

    using Rect = AccessibilityRect;

    /* Where `id` is on the surface: see `accessibility_bounds`. */
    Rect bounds(Id id) const { return accessibility_bounds(nodes, id); }

    /* The surface-local origin of the space `node`'s x, y and text ranges are given in. */
    Rect space_of(const Node &node) const { return accessibility_space(nodes, node); }

  private:
    void detach(Id parent, Id child) {
        const auto found = children_.find(parent);
        if (found == children_.end())
            return;
        auto &list = found->second;
        list.erase(std::remove(list.begin(), list.end(), child), list.end());
        if (list.empty())
            children_.erase(found);
    }

    std::unordered_map<Id, std::vector<Id>> children_;
};

} // namespace nk::core
