#include "nativekit.h"
#include "nativekit_accessibility.h"
#include "nativekit_graphics.h"
#include "nativekit_window.h"

#include <assert.h>
#include <atk/atk.h>
#include <gtk/gtk.h>
#include <string.h>

static nk_accessibility_node make_node(uint32_t id, uint32_t parent, uint32_t role,
                                       const char *label, const char *value) {
    nk_accessibility_node node = {0};
    node.struct_size = sizeof(node);
    node.id = id;
    node.parent_id = parent;
    node.role = role;
    node.states = NK_ACCESSIBILITY_FOCUSABLE;
    node.actions = NK_ACCESSIBILITY_CAN_ACTIVATE | NK_ACCESSIBILITY_CAN_FOCUS |
                   NK_ACCESSIBILITY_CAN_SET_SELECTION | NK_ACCESSIBILITY_CAN_SET_VALUE;
    node.width = 120;
    node.height = 32;
    node.label = label;
    node.value = value;
    node.document_length = value ? 5 : 0;
    node.selection_start = value ? 1 : NK_ACCESSIBILITY_TEXT_POSITION_NONE;
    node.selection_end = value ? 3 : NK_ACCESSIBILITY_TEXT_POSITION_NONE;
    return node;
}

static void find_area(GtkWidget *widget, gpointer out) {
    GtkWidget **found = out;
    if (*found)
        return;
    if (strcmp(G_OBJECT_TYPE_NAME(widget), "NkGLArea") == 0) {
        *found = widget;
        return;
    }
    if (GTK_IS_CONTAINER(widget))
        gtk_container_forall(GTK_CONTAINER(widget), find_area, out);
}

static AtkObject *surface_accessible(void) {
    GtkWidget *area = NULL;
    GList *windows = gtk_window_list_toplevels();
    for (GList *item = windows; item && !area; item = item->next)
        find_area(GTK_WIDGET(item->data), &area);
    g_list_free(windows);
    assert(area);
    return gtk_widget_get_accessible(area);
}

/* Borrowed: the parent's child list keeps it. */
static AtkObject *child_at(AtkObject *parent, int index) {
    AtkObject *child = atk_object_ref_accessible_child(parent, index);
    assert(child);
    g_object_unref(child);
    return child;
}

static int has_name(AtkObject *object, const char *name) {
    const char *actual = atk_object_get_name(object);
    return actual && strcmp(actual, name) == 0;
}

static void count_children_changed(AtkObject *object, guint index, gpointer child,
                                   gpointer counter) {
    (void)object;
    (void)index;
    (void)child;
    ++*(int *)counter;
}

static nk_result apply(nk_surface surface, const nk_accessibility_node *nodes, uint32_t count,
                       const nk_accessibility_node_id *removed, uint32_t removed_count) {
    nk_accessibility_update update = {0};
    update.struct_size = sizeof(update);
    update.nodes = nodes;
    update.node_count = count;
    update.removed_nodes = removed;
    update.removed_node_count = removed_count;
    return nk_surface_accessibility_update(surface, &update);
}

/* An update changes the ATK tree in place: objects stay while their nodes do, and only the parents
   whose children changed announce it. */
static void check_incremental_updates(nk_surface surface) {
    AtkObject *root = surface_accessible();
    nk_accessibility_node tree[4];
    tree[0] = make_node(1, NK_ACCESSIBILITY_ROOT, NK_ACCESSIBILITY_GROUP, "Document", NULL);
    tree[1] = make_node(10, 1, NK_ACCESSIBILITY_BUTTON, "A", NULL);
    tree[1].child_index = 2;
    tree[2] = make_node(11, 1, NK_ACCESSIBILITY_BUTTON, "B", NULL);
    tree[2].child_index = 0;
    tree[3] = make_node(12, 1, NK_ACCESSIBILITY_BUTTON, "C", NULL);
    tree[3].child_index = 1;
    assert(apply(surface, tree, 4, NULL, 0) == NK_OK);
    assert(atk_object_get_n_accessible_children(root) == 1);
    AtkObject *document = child_at(root, 0);
    assert(has_name(document, "Document"));
    assert(atk_object_get_n_accessible_children(document) == 3);
    AtkObject *b = child_at(document, 0), *c = child_at(document, 1), *a = child_at(document, 2);
    assert(has_name(b, "B") && has_name(c, "C") && has_name(a, "A"));
    assert(atk_object_get_index_in_parent(a) == 2 && atk_object_get_parent(a) == document);

    int root_changes = 0, document_changes = 0;
    g_signal_connect(root, "children-changed", G_CALLBACK(count_children_changed), &root_changes);
    g_signal_connect(document, "children-changed", G_CALLBACK(count_children_changed),
                     &document_changes);

    nk_accessibility_node renamed = tree[2];
    renamed.label = "B2";
    assert(apply(surface, &renamed, 1, NULL, 0) == NK_OK);
    assert(child_at(root, 0) == document && child_at(document, 0) == b && has_name(b, "B2"));
    assert(root_changes == 0 && document_changes == 0);

    nk_accessibility_node added = make_node(13, 1, NK_ACCESSIBILITY_BUTTON, "D", NULL);
    added.child_index = 3;
    assert(apply(surface, &added, 1, NULL, 0) == NK_OK);
    assert(atk_object_get_n_accessible_children(document) == 4 &&
           has_name(child_at(document, 3), "D"));
    assert(child_at(document, 0) == b && child_at(document, 2) == a);
    assert(root_changes == 0 && document_changes == 1);

    nk_accessibility_node nested = make_node(20, 12, NK_ACCESSIBILITY_TEXT, "Inner", NULL);
    assert(apply(surface, &nested, 1, NULL, 0) == NK_OK);
    assert(atk_object_get_n_accessible_children(c) == 1);
    const nk_accessibility_node_id removed = 12;
    assert(apply(surface, NULL, 0, &removed, 1) == NK_OK);
    assert(atk_object_get_n_accessible_children(document) == 3);
    assert(child_at(document, 0) == b && child_at(document, 1) == a &&
           has_name(child_at(document, 2), "D"));
    const nk_accessibility_node_id gone = 20;
    assert(apply(surface, NULL, 0, &gone, 1) != NK_OK);

    nk_accessibility_node rejected[2];
    rejected[0] = renamed;
    rejected[0].label = "B3";
    rejected[1] = make_node(30, 999, NK_ACCESSIBILITY_BUTTON, "Orphan", NULL);
    assert(apply(surface, rejected, 2, NULL, 0) != NK_OK);
    assert(has_name(b, "B2") && atk_object_get_n_accessible_children(document) == 3);

    nk_accessibility_node moved = tree[1];
    moved.parent_id = 11;
    moved.child_index = 0;
    assert(apply(surface, &moved, 1, NULL, 0) == NK_OK);
    assert(atk_object_get_n_accessible_children(document) == 2);
    assert(atk_object_get_n_accessible_children(b) == 1 && child_at(b, 0) == a);
    assert(atk_object_get_parent(a) == b);

    g_signal_handlers_disconnect_by_func(root, G_CALLBACK(count_children_changed), &root_changes);
    g_signal_handlers_disconnect_by_func(document, G_CALLBACK(count_children_changed),
                                         &document_changes);
    assert(nk_surface_accessibility_clear(surface) == NK_OK);
    assert(atk_object_get_n_accessible_children(root) == 0);
}

/* Extents relative to `reference`'s, as ATK reports them in window coordinates. */
static void extents(AtkObject *object, AtkObject *reference, gint *x, gint *y, gint *width,
                    gint *height) {
    gint origin_x = 0, origin_y = 0, ignored = 0;
    atk_component_get_extents(ATK_COMPONENT(reference), &origin_x, &origin_y, &ignored, &ignored,
                              ATK_XY_WINDOW);
    atk_component_get_extents(ATK_COMPONENT(object), x, y, width, height, ATK_XY_WINDOW);
    *x -= origin_x;
    *y -= origin_y;
}

/* Relative bounds are placed after the parent and clipped by what the ancestors clip, so moving a
   scrolled container moves its rows without them being sent again. */
static void check_relative_bounds(nk_surface surface) {
    AtkObject *root = surface_accessible();
    nk_accessibility_node tree[4];
    tree[0] = make_node(1, NK_ACCESSIBILITY_ROOT, NK_ACCESSIBILITY_SCROLL_AREA, "Viewport", NULL);
    tree[0].x = 10;
    tree[0].y = 20;
    tree[0].width = 100;
    tree[0].height = 50;
    tree[0].flags = NK_ACCESSIBILITY_NODE_RELATIVE_BOUNDS | NK_ACCESSIBILITY_NODE_CLIPS_VERTICALLY;
    tree[0].clip_width = 100;
    tree[0].clip_height = 50;
    tree[1] = make_node(2, 1, NK_ACCESSIBILITY_GROUP, "Content", NULL);
    tree[1].width = 100;
    tree[1].height = 200;
    tree[1].flags = NK_ACCESSIBILITY_NODE_RELATIVE_BOUNDS;
    tree[2] = make_node(3, 2, NK_ACCESSIBILITY_BUTTON, "Row", NULL);
    tree[2].x = 5;
    tree[2].y = 30;
    tree[2].width = 150;
    tree[2].height = 40;
    tree[2].flags = NK_ACCESSIBILITY_NODE_RELATIVE_BOUNDS;
    tree[3] = make_node(4, 2, NK_ACCESSIBILITY_BUTTON, "Popup", NULL);
    tree[3].x = 200;
    tree[3].y = 7;
    tree[3].width = 30;
    tree[3].height = 9;
    tree[3].child_index = 1;
    assert(apply(surface, tree, 4, NULL, 0) == NK_OK);
    AtkObject *viewport = child_at(root, 0), *content = child_at(viewport, 0);
    AtkObject *row = child_at(content, 0), *popup = child_at(content, 1);
    gint x = 0, y = 0, width = 0, height = 0;
    extents(row, viewport, &x, &y, &width, &height);
    /* Placed at 15,50 on the surface, 5,30 from the viewport at 10,20, which clips it vertically
       at 70 but not horizontally. */
    assert(x == 5 && y == 30 && width == 150 && height == 20);
    extents(popup, viewport, &x, &y, &width, &height);
    assert(x == 190 && y == -13 && width == 30 && height == 9);

    /* Scrolling moves the content alone. */
    nk_accessibility_node scrolled = tree[1];
    scrolled.y = -25;
    assert(apply(surface, &scrolled, 1, NULL, 0) == NK_OK);
    extents(row, viewport, &x, &y, &width, &height);
    assert(x == 5 && y == 5 && width == 150 && height == 40);
    scrolled.y = -100;
    assert(apply(surface, &scrolled, 1, NULL, 0) == NK_OK);
    extents(row, viewport, &x, &y, &width, &height);
    assert(height == 0);

    /* A clip rectangle other than the node's edges: the content clips its rows horizontally from
       20 left of its edge to 60, as content clipped to a container it does not fill. */
    nk_accessibility_node clipped = tree[1];
    clipped.flags =
        NK_ACCESSIBILITY_NODE_RELATIVE_BOUNDS | NK_ACCESSIBILITY_NODE_CLIPS_HORIZONTALLY;
    clipped.clip_x = -20;
    clipped.clip_width = 80;
    clipped.clip_height = 200;
    assert(apply(surface, &clipped, 1, NULL, 0) == NK_OK);
    extents(row, viewport, &x, &y, &width, &height);
    assert(x == 5 && y == 30 && width == 55 && height == 20);
    /* The content itself is clipped at 60 too, and still by the viewport below 50. */
    extents(content, viewport, &x, &y, &width, &height);
    assert(x == 0 && y == 0 && width == 60 && height == 50);
    clipped.clip_width = -1;
    assert(apply(surface, &clipped, 1, NULL, 0) != NK_OK);

    nk_accessibility_node unknown = tree[2];
    unknown.flags = 1u << 7;
    assert(apply(surface, &unknown, 1, NULL, 0) != NK_OK);
    assert(nk_surface_accessibility_clear(surface) == NK_OK);
}

int main(void) {
    nk_init_options init = {0};
    init.struct_size = sizeof(init);
    init.api_version = NK_API_VERSION;
    assert(nk_init(&init) == NK_OK);

    nk_window_options window_options = {0};
    window_options.struct_size = sizeof(window_options);
    window_options.flags = NK_WINDOW_HIDDEN;
    window_options.width = 320;
    window_options.height = 240;
    nk_window window = NK_INVALID_HANDLE;
    assert(nk_window_create(&window_options, &window) == NK_OK);

    nk_surface_options surface_options = {0};
    surface_options.struct_size = sizeof(surface_options);
    surface_options.flags = NK_SURFACE_HIDDEN;
    surface_options.api = NK_GRAPHICS_OPENGL;
    surface_options.width = 320;
    surface_options.height = 240;
    nk_surface surface = NK_INVALID_HANDLE;
    assert(nk_surface_create(window, &surface_options, &surface) == NK_OK);
    check_incremental_updates(surface);
    check_relative_bounds(surface);

    nk_accessibility_node root =
        make_node(1, NK_ACCESSIBILITY_ROOT, NK_ACCESSIBILITY_GROUP, "Document", NULL);
    assert(nk_surface_accessibility_set_node(surface, &root) == NK_OK);
    nk_accessibility_node field = make_node(2, 1, NK_ACCESSIBILITY_TEXT_FIELD, "Name", "Hello");
    assert(nk_surface_accessibility_set_node(surface, &field) == NK_OK);
    assert(nk_surface_accessibility_set_focus(surface, 2) == NK_OK);

    nk_accessibility_text_range range = {0, 5, 0, 0, 80, 24};
    assert(nk_surface_accessibility_set_text_ranges(surface, 2, &range, 1) == NK_OK);

    nk_accessibility_update update = {0};
    update.struct_size = sizeof(update);
    update.flags = NK_ACCESSIBILITY_UPDATE_FOCUS;
    update.nodes = &field;
    update.node_count = 1;
    update.focus = 2;
    assert(nk_surface_accessibility_update(surface, &update) == NK_OK);
    assert(nk_surface_accessibility_remove_node(surface, 1) == NK_OK);
    assert(nk_surface_accessibility_clear(surface) == NK_OK);

    assert(nk_surface_destroy(surface) == NK_OK);
    assert(nk_window_destroy(window) == NK_OK);
    nk_shutdown();
    return 0;
}
