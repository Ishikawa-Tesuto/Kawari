#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <gio/gio.h>

#include "studio_app_icon.hpp"
#include "studio_tray.hpp"

#include <cstdio>
#include <cstring>
#include <memory>

namespace studio { namespace tray {
namespace {
constexpr char watcher[] = "org.kde.StatusNotifierWatcher";
constexpr char watcher_path[] = "/StatusNotifierWatcher";
constexpr char item_path[] = "/StatusNotifierItem";
constexpr char menu_path[] = "/MenuBar";
constexpr char dbus[] = "org.freedesktop.DBus";
constexpr char interface_xml[] = R"xml(
<node>
  <interface name="org.kde.StatusNotifierItem">
    <property name="Category" type="s" access="read"/>
    <property name="Id" type="s" access="read"/>
    <property name="Title" type="s" access="read"/>
    <property name="Status" type="s" access="read"/>
    <property name="IconName" type="s" access="read"/>
    <property name="IconPixmap" type="a(iiay)" access="read"/>
    <property name="ItemIsMenu" type="b" access="read"/>
    <property name="Menu" type="o" access="read"/>
    <method name="Activate"><arg type="i" direction="in"/><arg type="i" direction="in"/></method>
    <method name="SecondaryActivate"><arg type="i" direction="in"/><arg type="i" direction="in"/></method>
    <method name="ContextMenu"><arg type="i" direction="in"/><arg type="i" direction="in"/></method>
  </interface>
  <interface name="com.canonical.dbusmenu">
    <property name="Version" type="u" access="read"/>
    <property name="TextDirection" type="s" access="read"/>
    <property name="Status" type="s" access="read"/>
    <property name="IconThemePath" type="as" access="read"/>
    <method name="GetLayout"><arg type="i" direction="in"/><arg type="i" direction="in"/><arg type="as" direction="in"/><arg type="u" direction="out"/><arg type="(ia{sv}av)" direction="out"/></method>
    <method name="GetGroupProperties"><arg type="ai" direction="in"/><arg type="as" direction="in"/><arg type="a(ia{sv})" direction="out"/></method>
    <method name="GetProperty"><arg type="i" direction="in"/><arg type="s" direction="in"/><arg type="v" direction="out"/></method>
    <method name="Event"><arg type="i" direction="in"/><arg type="s" direction="in"/><arg type="v" direction="in"/><arg type="u" direction="in"/></method>
    <method name="EventGroup"><arg type="a(isvu)" direction="in"/><arg type="ai" direction="out"/></method>
    <method name="AboutToShow"><arg type="i" direction="in"/><arg type="b" direction="out"/></method>
    <method name="AboutToShowGroup"><arg type="ai" direction="in"/><arg type="ai" direction="out"/><arg type="ai" direction="out"/></method>
  </interface>
</node>
)xml";

using Variant = std::unique_ptr<GVariant, decltype(&g_variant_unref)>;
enum class Action { None, Show, Quit };
enum MenuId { Root = 0, OpenStudio = 1, Quit = 2 };

bool equal(const char* a, const char* b) { return std::strcmp(a, b) == 0; }
bool valid_id(int id) { return id >= Root && id <= Quit; }

GVariant* menu_property(int id, const char* name) {
    if (equal(name, "enabled") || equal(name, "visible")) return g_variant_new_boolean(true);
    if (id == Root && equal(name, "children-display")) return g_variant_new_string("submenu");
    if (id != Root && equal(name, "label")) return g_variant_new_string(id == OpenStudio ? "Open Studio" : "Quit");
    return nullptr;
}

GVariant* menu_properties(int id, GVariant* names) {
    GVariantBuilder props;
    g_variant_builder_init(&props, G_VARIANT_TYPE_VARDICT);
    for (const char* name : {"label", "children-display", "enabled", "visible"}) {
        if (g_variant_n_children(names) != 0) {
            GVariantIter iter;
            g_variant_iter_init(&iter, names);
            const char* requested;
            bool selected = false;
            while (g_variant_iter_next(&iter, "&s", &requested)) {
                if (equal(name, requested)) { selected = true; break; }
            }
            if (!selected) continue;
        }
        if (auto* value = menu_property(id, name)) g_variant_builder_add(&props, "{sv}", name, value);
    }
    return g_variant_builder_end(&props);
}

GVariant* menu_layout(int id, int depth, GVariant* names) {
    GVariantBuilder children;
    g_variant_builder_init(&children, G_VARIANT_TYPE("av"));
    if (id == Root && depth != 0) {
        g_variant_builder_add(&children, "v", menu_layout(OpenStudio, 0, names));
        g_variant_builder_add(&children, "v", menu_layout(Quit, 0, names));
    }
    return g_variant_new("(i@a{sv}av)", id, menu_properties(id, names), &children);
}

void invalid_item(GDBusMethodInvocation* call) {
    g_dbus_method_invocation_return_error_literal(call, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS, "Unknown menu item or property");
}

class Tray {
    GMainContext* context = g_main_context_new();
    GDBusConnection* bus = nullptr;
    GDBusNodeInfo* info = nullptr;
    guint item = 0, menu = 0, watcher_subscription = 0, host_subscription = 0;
    std::vector<unsigned char> pixels;
    Action action = Action::None;

    static GVariant* property(GDBusConnection*, const char*, const char* path, const char*,
                              const char* name, GError**, gpointer data) {
        const auto& self = *static_cast<Tray*>(data);
        if (equal(path, menu_path)) {
            if (equal(name, "Version")) return g_variant_new_uint32(3);
            if (equal(name, "TextDirection")) return g_variant_new_string("ltr");
            if (equal(name, "Status")) return g_variant_new_string("normal");
            if (equal(name, "IconThemePath")) return g_variant_new_strv(nullptr, 0);
            return nullptr;
        }
        if (equal(name, "Category")) return g_variant_new_string("ApplicationStatus");
        if (equal(name, "Id") || equal(name, "Title")) return g_variant_new_string("Kawari");
        if (equal(name, "Status")) return g_variant_new_string("Active");
        if (equal(name, "IconName")) return g_variant_new_string("ru.tesutoidclub.Kawari");
        if (equal(name, "ItemIsMenu")) return g_variant_new_boolean(false);
        if (equal(name, "Menu")) return g_variant_new_object_path(menu_path);
        if (equal(name, "IconPixmap")) {
            GVariantBuilder entries;
            g_variant_builder_init(&entries, G_VARIANT_TYPE("a(iiay)"));
            if (!self.pixels.empty()) {
                auto* bytes = g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, self.pixels.data(), self.pixels.size(), 1);
                g_variant_builder_add(&entries, "(ii@ay)", app_icon::tray_icon_size, app_icon::tray_icon_size, bytes);
            }
            return g_variant_builder_end(&entries);
        }
        return nullptr;
    }

    void select(Action next) {
        if (action != Action::Quit) action = next;
    }

    bool event(int id, const char* name) {
        if (!valid_id(id)) return false;
        if (equal(name, "clicked")) {
            if (id == OpenStudio) select(Action::Show);
            if (id == Quit) select(Action::Quit);
        }
        return true;
    }

    static void method(GDBusConnection*, const char*, const char* path, const char*, const char* name,
                       GVariant* args, GDBusMethodInvocation* call, gpointer data) {
        auto& self = *static_cast<Tray*>(data);
        GVariant* reply = nullptr;
        if (equal(path, item_path)) {
            if (!equal(name, "ContextMenu")) self.select(Action::Show);
        } else if (equal(name, "GetLayout")) {
            int id, depth;
            GVariant* names;
            g_variant_get(args, "(ii@as)", &id, &depth, &names);
            const Variant properties(names, g_variant_unref);
            if (!valid_id(id)) return invalid_item(call);
            reply = g_variant_new("(u@(ia{sv}av))", 1u, menu_layout(id, depth, names));
        } else if (equal(name, "GetGroupProperties")) {
            Variant ids(g_variant_get_child_value(args, 0), g_variant_unref);
            Variant names(g_variant_get_child_value(args, 1), g_variant_unref);
            GVariantBuilder group;
            g_variant_builder_init(&group, G_VARIANT_TYPE("a(ia{sv})"));
            if (g_variant_n_children(ids.get()) == 0) {
                for (int id = Root; id <= Quit; ++id)
                    g_variant_builder_add(&group, "(i@a{sv})", id, menu_properties(id, names.get()));
            } else {
                GVariantIter iter;
                g_variant_iter_init(&iter, ids.get());
                int id;
                while (g_variant_iter_next(&iter, "i", &id)) {
                    if (valid_id(id)) g_variant_builder_add(&group, "(i@a{sv})", id, menu_properties(id, names.get()));
                }
            }
            reply = g_variant_new("(a(ia{sv}))", &group);
        } else if (equal(name, "GetProperty")) {
            int id;
            const char* key;
            g_variant_get(args, "(i&s)", &id, &key);
            auto* value = valid_id(id) ? menu_property(id, key) : nullptr;
            if (!value) return invalid_item(call);
            reply = g_variant_new("(v)", value);
        } else if (equal(name, "Event")) {
            int id;
            const char* event_name;
            g_variant_get_child(args, 0, "i", &id);
            g_variant_get_child(args, 1, "&s", &event_name);
            if (!self.event(id, event_name)) return invalid_item(call);
        } else if (equal(name, "EventGroup")) {
            Variant events(g_variant_get_child_value(args, 0), g_variant_unref);
            GVariantIter iter;
            g_variant_iter_init(&iter, events.get());
            GVariantBuilder errors;
            g_variant_builder_init(&errors, G_VARIANT_TYPE("ai"));
            while (auto* fields = g_variant_iter_next_value(&iter)) {
                Variant fields_ref(fields, g_variant_unref);
                int id;
                const char* event_name;
                g_variant_get_child(fields, 0, "i", &id);
                g_variant_get_child(fields, 1, "&s", &event_name);
                if (!self.event(id, event_name)) g_variant_builder_add(&errors, "i", id);
            }
            reply = g_variant_new("(ai)", &errors);
        } else if (equal(name, "AboutToShow")) {
            reply = g_variant_new("(b)", false);
        } else if (equal(name, "AboutToShowGroup")) {
            reply = g_variant_new("(@ai@ai)", g_variant_new_array(G_VARIANT_TYPE_INT32, nullptr, 0),
                                 g_variant_new_array(G_VARIANT_TYPE_INT32, nullptr, 0));
        }
        g_dbus_method_invocation_return_value(call, reply);
    }

    Variant call(const char* destination, const char* path, const char* interface_name, const char* method_name,
                 GVariant* parameters, const GVariantType* reply) {
        return Variant(g_dbus_connection_call_sync(bus, destination, path, interface_name, method_name, parameters,
                       reply, G_DBUS_CALL_FLAGS_NO_AUTO_START, 500, nullptr, nullptr), g_variant_unref);
    }

    static void watcher_changed(GDBusConnection*, const char*, const char*, const char*, const char*,
                                GVariant* args, gpointer data) {
        const char* old_owner;
        g_variant_get_child(args, 1, "&s", &old_owner);
        if (*old_owner) static_cast<Tray*>(data)->select(Action::Show);
    }

    static void host_removed(GDBusConnection*, const char*, const char*, const char*, const char*,
                             GVariant*, gpointer data) {
        static_cast<Tray*>(data)->select(Action::Show);
    }

    bool register_item() {
        std::unique_ptr<char, decltype(&g_free)> address(g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, nullptr, nullptr), g_free);
        if (!address) return false;
        bus = g_dbus_connection_new_for_address_sync(address.get(), static_cast<GDBusConnectionFlags>(
            G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
            nullptr, nullptr, nullptr);
        if (!bus) return false;
        g_dbus_connection_set_exit_on_close(bus, false);
        watcher_subscription = g_dbus_connection_signal_subscribe(bus, dbus, dbus, "NameOwnerChanged",
            "/org/freedesktop/DBus", watcher, G_DBUS_SIGNAL_FLAGS_NONE, watcher_changed, this, nullptr);
        auto owner = call(dbus, "/org/freedesktop/DBus", dbus, "GetNameOwner", g_variant_new("(s)", watcher),
                          G_VARIANT_TYPE("(s)"));
        if (!owner) return false;
        const char* owner_name;
        g_variant_get(owner.get(), "(&s)", &owner_name);
        host_subscription = g_dbus_connection_signal_subscribe(bus, owner_name, watcher, "StatusNotifierHostUnregistered",
            watcher_path, nullptr, G_DBUS_SIGNAL_FLAGS_NONE, host_removed, this, nullptr);
        auto host = call(owner_name, watcher_path, "org.freedesktop.DBus.Properties", "Get",
                         g_variant_new("(ss)", watcher, "IsStatusNotifierHostRegistered"), G_VARIANT_TYPE("(v)"));
        if (!host) return false;
        GVariant* host_registered;
        g_variant_get(host.get(), "(v)", &host_registered);
        const Variant registered(host_registered, g_variant_unref);
        if (!g_variant_is_of_type(registered.get(), G_VARIANT_TYPE_BOOLEAN) ||
            !g_variant_get_boolean(registered.get())) return false;

        pixels = app_icon::tray_argb_pixels();
        info = g_dbus_node_info_new_for_xml(interface_xml, nullptr);
        if (!info) return false;
        static const GDBusInterfaceVTable vtable{method, property, nullptr, {}};
        item = g_dbus_connection_register_object(bus, item_path, info->interfaces[0], &vtable, this, nullptr, nullptr);
        menu = g_dbus_connection_register_object(bus, menu_path, info->interfaces[1], &vtable, this, nullptr, nullptr);
        if (!item || !menu) return false;
        return bool(call(owner_name, watcher_path, watcher, "RegisterStatusNotifierItem",
                         g_variant_new("(s)", g_dbus_connection_get_unique_name(bus)), G_VARIANT_TYPE_UNIT));
    }

public:
    bool start() {
        g_main_context_push_thread_default(context);
        const bool started = register_item();
        g_main_context_pop_thread_default(context);
        return started;
    }

    ~Tray() {
        if (bus) {
            if (watcher_subscription) g_dbus_connection_signal_unsubscribe(bus, watcher_subscription);
            if (host_subscription) g_dbus_connection_signal_unsubscribe(bus, host_subscription);
            if (item) g_dbus_connection_unregister_object(bus, item);
            if (menu) g_dbus_connection_unregister_object(bus, menu);
            if (!g_dbus_connection_is_closed(bus)) {
                g_dbus_connection_flush_sync(bus, nullptr, nullptr);
                g_dbus_connection_close_sync(bus, nullptr, nullptr);
            }
            g_object_unref(bus);
        }
        if (info) g_dbus_node_info_unref(info);
        g_main_context_unref(context);
    }

    Action poll() {
        for (int i = 0; i < 16 && g_main_context_iteration(context, false); ++i) {}
        if (g_dbus_connection_is_closed(bus)) select(Action::Show);
        return action;
    }
};

std::unique_ptr<Tray> tray_item;
bool pending_hide = false;
bool failed = false;
}

void request_hide() { pending_hide = true; }
bool hide_failed() { return failed; }

bool update(GLFWwindow* window) {
    if (pending_hide) {
        pending_hide = false;
        if (!tray_item) {
            std::unique_ptr<Tray> candidate(new Tray);
            failed = !candidate->start();
            if (failed) {
                std::fprintf(stderr, "[tray] No StatusNotifier host available; keeping the studio visible\n");
            } else {
                glfwHideWindow(window);
                tray_item = std::move(candidate);
            }
        }
    }
    if (!tray_item) return false;
    const auto action = tray_item->poll();
    if (action == Action::None) return false;
    tray_item.reset();
    if (action == Action::Quit) {
        glfwSetWindowShouldClose(window, GLFW_TRUE);
        return false;
    }
    glfwShowWindow(window);
    return true;
}

void shutdown() { tray_item.reset(); }

}}
