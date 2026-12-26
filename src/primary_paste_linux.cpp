#include "primary_paste_linux.hpp"

#if defined(__linux__)

#include <dbus/dbus.h>
#include <dlfcn.h>
#include <strings.h>

#include <cstdlib>
#include <sstream>
#include <string>
#include <type_traits>

namespace primary_paste {
namespace {

// XDG_CURRENT_DESKTOP is a list: "GNOME", "ubuntu:GNOME".
bool on_gnome() {
    const char* desktop = std::getenv("XDG_CURRENT_DESKTOP");
    std::istringstream names(desktop ? desktop : "");
    for (std::string name; std::getline(names, name, ':');) {
        if (strcasecmp(name.c_str(), "GNOME") == 0) return true;
    }
    return false;
}

// Opened at run time, as in print_linux.cpp, so sink runs without it.
struct Bus {
    decltype(&dbus_threads_init_default) threads_init_default;
    decltype(&dbus_bus_get_private) bus_get_private;
    decltype(&dbus_connection_set_exit_on_disconnect) set_exit_on_disconnect;
    decltype(&dbus_connection_close) close;
    decltype(&dbus_connection_unref) conn_unref;
    decltype(&dbus_message_new_method_call) new_method_call;
    decltype(&dbus_message_append_args) append_args;
    decltype(&dbus_connection_send_with_reply_and_block) send_and_block;
    decltype(&dbus_message_unref) msg_unref;
    decltype(&dbus_message_iter_init) iter_init;
    decltype(&dbus_message_iter_get_arg_type) arg_type;
    decltype(&dbus_message_iter_recurse) recurse;
    decltype(&dbus_message_iter_get_basic) get_basic;
};

const Bus* bus() {
    static const Bus* loaded = []() -> const Bus* {
        void* lib = dlopen("libdbus-1.so.3", RTLD_NOW | RTLD_LOCAL);
        if (!lib) return nullptr;
        static Bus b;
        bool ok = true;
        const auto bind = [&](auto& fn, const char* name) {
            fn = reinterpret_cast<std::decay_t<decltype(fn)>>(dlsym(lib, name));
            ok = ok && fn;
        };
        bind(b.threads_init_default, "dbus_threads_init_default");
        bind(b.bus_get_private, "dbus_bus_get_private");
        bind(b.set_exit_on_disconnect, "dbus_connection_set_exit_on_disconnect");
        bind(b.close, "dbus_connection_close");
        bind(b.conn_unref, "dbus_connection_unref");
        bind(b.new_method_call, "dbus_message_new_method_call");
        bind(b.append_args, "dbus_message_append_args");
        bind(b.send_and_block, "dbus_connection_send_with_reply_and_block");
        bind(b.msg_unref, "dbus_message_unref");
        bind(b.iter_init, "dbus_message_iter_init");
        bind(b.arg_type, "dbus_message_iter_get_arg_type");
        bind(b.recurse, "dbus_message_iter_recurse");
        bind(b.get_basic, "dbus_message_iter_get_basic");
        // Printing uses libdbus from a thread of its own.
        return ok && b.threads_init_default() ? &b : nullptr;
    }();
    return loaded;
}

// GNOME's setting, or its default (off) if it can't be read.
bool gnome_setting() {
    const Bus* b = bus();
    DBusConnection* conn = b ? b->bus_get_private(DBUS_BUS_SESSION, nullptr) : nullptr;
    if (!conn) return false;
    b->set_exit_on_disconnect(conn, FALSE);
    bool on = false;
    // Read, not the newer ReadOne, which older portals lack.
    if (DBusMessage* msg = b->new_method_call("org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                                              "org.freedesktop.portal.Settings", "Read")) {
        const char* space = "org.gnome.desktop.interface";
        const char* key = "gtk-enable-primary-paste";
        DBusMessage* reply = nullptr;
        if (b->append_args(msg, DBUS_TYPE_STRING, &space, DBUS_TYPE_STRING, &key, DBUS_TYPE_INVALID)) {
            reply = b->send_and_block(conn, msg, 1000, nullptr);
        }
        b->msg_unref(msg);
        if (reply) {
            // The answer is a variant in a variant.
            DBusMessageIter it, inner;
            if (b->iter_init(reply, &it)) {
                while (b->arg_type(&it) == DBUS_TYPE_VARIANT) {
                    b->recurse(&it, &inner);
                    it = inner;
                }
                if (b->arg_type(&it) == DBUS_TYPE_BOOLEAN) {
                    dbus_bool_t value = FALSE;
                    b->get_basic(&it, &value);
                    on = value;
                }
            }
            b->msg_unref(reply);
        }
    }
    b->close(conn);
    b->conn_unref(conn);
    return on;
}

} // namespace

bool enabled() {
    static const bool gnome = on_gnome();
    return !gnome || gnome_setting();
}

} // namespace primary_paste

#endif
