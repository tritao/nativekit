#pragma once

#include "nativekit_accessibility.h"

#include <algorithm>
#include <cstddef>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace nk::core {

/*
 * The platform-neutral half of a custom surface's accessibility tree: its nodes by id and each
 * parent's children in child_index order, changed in place by updates. A backend keeps one per
 * surface and mirrors into its platform objects only what an update changed, so an update costs
 * what it changes, not the size of the tree.
 *
 * `Node` has `id`, `parent` and `child_index`, and may have `text_ranges`, which are set apart from
 * updates and so are kept when an update sets the node again. `nodes` is read freely and a node's
 * other fields may be changed in place; its place in the tree changes only through `apply` and
 * `clear`.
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
