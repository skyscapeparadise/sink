#include "print_linux.hpp"

#if defined(__linux__)

#include <SDL3/SDL.h>
#include <dbus/dbus.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <thread>
#include <type_traits>
#include <vector>

namespace print_linux {
namespace {

// Binds `fn` to `name` in `lib`; false (and `ok` false) if it isn't there.
template <typename Fn>
void bind(void* lib, Fn& fn, const char* name, bool& ok) {
    fn = reinterpret_cast<Fn>(dlsym(lib, name));
    ok = ok && fn;
}

// ---- Pango and Cairo: the text as a PDF ------------------------------------

struct Rect {  // PangoRectangle
    int x, y, width, height;
};
constexpr int kPangoScale = 1024;  // PANGO_SCALE
constexpr int kWrapChar = 1;       // PANGO_WRAP_CHAR: wrap anywhere, as a terminal does

struct Text {
    void* (*pdf_surface_create)(const char*, double, double);
    int (*surface_status)(void*);
    void* (*create)(void*);
    void (*destroy)(void*);
    void (*surface_finish)(void*);
    void (*surface_destroy)(void*);
    void (*show_page)(void*);
    void (*move_to)(void*, double, double);
    void (*set_source_rgb)(void*, double, double, double);
    void* (*create_layout)(void*);
    void (*show_layout_line)(void*, void*);
    void* (*font_from_string)(const char*);
    void (*font_set_absolute_size)(void*, double);
    void (*font_free)(void*);
    void (*set_font)(void*, void*);
    void (*set_width)(void*, int);
    void (*set_wrap)(void*, int);
    void (*set_text)(void*, const char*, int);
    int (*line_count)(void*);
    void* (*line_at)(void*, int);
    void (*line_extents)(void*, Rect*, Rect*);
    void (*unref)(void*);
};

const Text* text_libs() {
    static const Text* loaded = []() -> const Text* {
        void* cairo = dlopen("libcairo.so.2", RTLD_NOW | RTLD_LOCAL);
        void* pango = dlopen("libpango-1.0.so.0", RTLD_NOW | RTLD_LOCAL);
        void* pangocairo = dlopen("libpangocairo-1.0.so.0", RTLD_NOW | RTLD_LOCAL);
        void* gobject = dlopen("libgobject-2.0.so.0", RTLD_NOW | RTLD_LOCAL);
        if (!cairo || !pango || !pangocairo || !gobject) return nullptr;
        static Text t;
        bool ok = true;
        bind(cairo, t.pdf_surface_create, "cairo_pdf_surface_create", ok);
        bind(cairo, t.surface_status, "cairo_surface_status", ok);
        bind(cairo, t.create, "cairo_create", ok);
        bind(cairo, t.destroy, "cairo_destroy", ok);
        bind(cairo, t.surface_finish, "cairo_surface_finish", ok);
        bind(cairo, t.surface_destroy, "cairo_surface_destroy", ok);
        bind(cairo, t.show_page, "cairo_show_page", ok);
        bind(cairo, t.move_to, "cairo_move_to", ok);
        bind(cairo, t.set_source_rgb, "cairo_set_source_rgb", ok);
        bind(pangocairo, t.create_layout, "pango_cairo_create_layout", ok);
        bind(pangocairo, t.show_layout_line, "pango_cairo_show_layout_line", ok);
        bind(pango, t.font_from_string, "pango_font_description_from_string", ok);
        bind(pango, t.font_set_absolute_size, "pango_font_description_set_absolute_size", ok);
        bind(pango, t.font_free, "pango_font_description_free", ok);
        bind(pango, t.set_font, "pango_layout_set_font_description", ok);
        bind(pango, t.set_width, "pango_layout_set_width", ok);
        bind(pango, t.set_wrap, "pango_layout_set_wrap", ok);
        bind(pango, t.set_text, "pango_layout_set_text", ok);
        bind(pango, t.line_count, "pango_layout_get_line_count", ok);
        bind(pango, t.line_at, "pango_layout_get_line_readonly", ok);
        bind(pango, t.line_extents, "pango_layout_line_get_extents", ok);
        bind(gobject, t.unref, "g_object_unref", ok);
        return ok ? &t : nullptr;
    }();
    return loaded;
}

// The text as lines: tabs to the next multiple of 8 columns, CRs dropped, no
// empty lines at the end -- as print_win.cpp has it.
std::vector<std::string> lines_of(const std::string& text) {
    std::vector<std::string> lines(1);
    size_t column = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '\n') {
            lines.emplace_back();
            column = 0;
        } else if (c == '\t') {
            const size_t n = 8 - column % 8;
            lines.back().append(n, ' ');
            column += n;
        } else if (c != '\r') {
            lines.back() += c;
            if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) ++column;  // a character's first byte
        }
    }
    while (lines.size() > 1 && lines.back().empty()) lines.pop_back();
    return lines;
}

// ---- D-Bus: the portal's print dialog --------------------------------------

struct Bus {
    dbus_bool_t (*threads_init_default)();
    void (*error_init)(DBusError*);
    void (*error_free)(DBusError*);
    dbus_bool_t (*error_is_set)(const DBusError*);
    DBusConnection* (*bus_get_private)(DBusBusType, DBusError*);
    void (*close)(DBusConnection*);
    void (*conn_unref)(DBusConnection*);
    void (*set_exit_on_disconnect)(DBusConnection*, dbus_bool_t);
    const char* (*unique_name)(DBusConnection*);
    void (*add_match)(DBusConnection*, const char*, DBusError*);
    DBusMessage* (*new_method_call)(const char*, const char*, const char*, const char*);
    void (*msg_unref)(DBusMessage*);
    DBusMessage* (*send_and_block)(DBusConnection*, DBusMessage*, int, DBusError*);
    void (*iter_init_append)(DBusMessage*, DBusMessageIter*);
    dbus_bool_t (*append_basic)(DBusMessageIter*, int, const void*);
    dbus_bool_t (*open_container)(DBusMessageIter*, int, const char*, DBusMessageIter*);
    dbus_bool_t (*close_container)(DBusMessageIter*, DBusMessageIter*);
    dbus_bool_t (*iter_init)(DBusMessage*, DBusMessageIter*);
    int (*arg_type)(DBusMessageIter*);
    void (*get_basic)(DBusMessageIter*, void*);
    dbus_bool_t (*next)(DBusMessageIter*);
    void (*recurse)(DBusMessageIter*, DBusMessageIter*);
    dbus_bool_t (*read_write)(DBusConnection*, int);
    DBusMessage* (*pop)(DBusConnection*);
    dbus_bool_t (*is_signal)(DBusMessage*, const char*, const char*);
    const char* (*get_path)(DBusMessage*);
};

const Bus* bus() {
    static const Bus* loaded = []() -> const Bus* {
        void* lib = dlopen("libdbus-1.so.3", RTLD_NOW | RTLD_LOCAL);
        if (!lib) return nullptr;
        static Bus b;
        bool ok = true;
        bind(lib, b.threads_init_default, "dbus_threads_init_default", ok);
        bind(lib, b.error_init, "dbus_error_init", ok);
        bind(lib, b.error_free, "dbus_error_free", ok);
        bind(lib, b.error_is_set, "dbus_error_is_set", ok);
        bind(lib, b.bus_get_private, "dbus_bus_get_private", ok);
        bind(lib, b.close, "dbus_connection_close", ok);
        bind(lib, b.conn_unref, "dbus_connection_unref", ok);
        bind(lib, b.set_exit_on_disconnect, "dbus_connection_set_exit_on_disconnect", ok);
        bind(lib, b.unique_name, "dbus_bus_get_unique_name", ok);
        bind(lib, b.add_match, "dbus_bus_add_match", ok);
        bind(lib, b.new_method_call, "dbus_message_new_method_call", ok);
        bind(lib, b.msg_unref, "dbus_message_unref", ok);
        bind(lib, b.send_and_block, "dbus_connection_send_with_reply_and_block", ok);
        bind(lib, b.iter_init_append, "dbus_message_iter_init_append", ok);
        bind(lib, b.append_basic, "dbus_message_iter_append_basic", ok);
        bind(lib, b.open_container, "dbus_message_iter_open_container", ok);
        bind(lib, b.close_container, "dbus_message_iter_close_container", ok);
        bind(lib, b.iter_init, "dbus_message_iter_init", ok);
        bind(lib, b.arg_type, "dbus_message_iter_get_arg_type", ok);
        bind(lib, b.get_basic, "dbus_message_iter_get_basic", ok);
        bind(lib, b.next, "dbus_message_iter_next", ok);
        bind(lib, b.recurse, "dbus_message_iter_recurse", ok);
        bind(lib, b.read_write, "dbus_connection_read_write", ok);
        bind(lib, b.pop, "dbus_connection_pop_message", ok);
        bind(lib, b.is_signal, "dbus_message_is_signal", ok);
        bind(lib, b.get_path, "dbus_message_get_path", ok);
        if (!ok || !b.threads_init_default()) return nullptr;
        return &b;
    }();
    return loaded;
}

constexpr const char* kPortal = "org.freedesktop.portal.Desktop";
constexpr const char* kPortalPath = "/org/freedesktop/portal/desktop";
constexpr const char* kPrint = "org.freedesktop.portal.Print";

// One entry of an a{sv} being written, holding a string, uint or bool.
void append_entry(const Bus& b, DBusMessageIter* dict, const char* key, int type, const void* value) {
    const char signature[2] = { static_cast<char>(type), '\0' };
    DBusMessageIter entry, variant;
    b.open_container(dict, DBUS_TYPE_DICT_ENTRY, nullptr, &entry);
    b.append_basic(&entry, DBUS_TYPE_STRING, &key);
    b.open_container(&entry, DBUS_TYPE_VARIANT, signature, &variant);
    b.append_basic(&variant, type, value);
    b.close_container(&entry, &variant);
    b.close_container(dict, &entry);
}

void append_empty_dict(const Bus& b, DBusMessageIter* args) {
    DBusMessageIter dict;
    b.open_container(args, DBUS_TYPE_ARRAY, "{sv}", &dict);
    b.close_container(args, &dict);
}

// What the dialog's Response carried that printing needs.
struct Chosen {
    uint32_t response = 2;  // 0 printed, 1 cancelled, 2 failed
    uint32_t token = 0;
    double width_mm = 0, height_mm = 0;
    bool landscape = false;
};

// Reads the variant at `it` as a double or string into the page setup.
void read_page_setup(const Bus& b, DBusMessageIter* dict, Chosen& c) {
    for (; b.arg_type(dict) == DBUS_TYPE_DICT_ENTRY; b.next(dict)) {
        DBusMessageIter entry, value;
        b.recurse(dict, &entry);
        const char* key = nullptr;
        b.get_basic(&entry, &key);
        b.next(&entry);
        b.recurse(&entry, &value);
        if (!key) continue;
        if (b.arg_type(&value) == DBUS_TYPE_DOUBLE) {
            double d = 0;
            b.get_basic(&value, &d);
            if (std::strcmp(key, "Width") == 0) c.width_mm = d;
            if (std::strcmp(key, "Height") == 0) c.height_mm = d;
        } else if (b.arg_type(&value) == DBUS_TYPE_STRING && std::strcmp(key, "Orientation") == 0) {
            const char* s = nullptr;
            b.get_basic(&value, &s);
            c.landscape = s && std::strstr(s, "landscape");
        }
    }
}

// Waits for the Response signal of the request at `handle`.
Chosen wait_for_response(const Bus& b, DBusConnection* conn, const std::string& handle) {
    Chosen c;
    while (b.read_write(conn, 1000)) {
        while (DBusMessage* msg = b.pop(conn)) {
            const char* path = b.get_path(msg);
            if (b.is_signal(msg, "org.freedesktop.portal.Request", "Response") && path && handle == path) {
                DBusMessageIter args, results;
                if (b.iter_init(msg, &args) && b.arg_type(&args) == DBUS_TYPE_UINT32) {
                    b.get_basic(&args, &c.response);
                    b.next(&args);
                    if (b.arg_type(&args) == DBUS_TYPE_ARRAY) {
                        b.recurse(&args, &results);
                        for (; b.arg_type(&results) == DBUS_TYPE_DICT_ENTRY; b.next(&results)) {
                            DBusMessageIter entry, value;
                            b.recurse(&results, &entry);
                            const char* key = nullptr;
                            b.get_basic(&entry, &key);
                            b.next(&entry);
                            b.recurse(&entry, &value);
                            if (!key) continue;
                            if (std::strcmp(key, "token") == 0 && b.arg_type(&value) == DBUS_TYPE_UINT32) {
                                b.get_basic(&value, &c.token);
                            } else if (std::strcmp(key, "page-setup") == 0 && b.arg_type(&value) == DBUS_TYPE_ARRAY) {
                                DBusMessageIter setup;
                                b.recurse(&value, &setup);
                                read_page_setup(b, &setup, c);
                            }
                        }
                    }
                }
                b.msg_unref(msg);
                return c;
            }
            b.msg_unref(msg);
        }
    }
    return c;  // the connection went
}

// Calls a Print method; its request's handle, or "" if the call failed
// (no portal, or no Print in it). `fill` appends the arguments.
template <typename Fill>
std::string call(const Bus& b, DBusConnection* conn, const char* method, Fill fill) {
    DBusMessage* msg = b.new_method_call(kPortal, kPortalPath, kPrint, method);
    if (!msg) return std::string();
    DBusMessageIter args;
    b.iter_init_append(msg, &args);
    fill(&args);
    DBusError err;
    b.error_init(&err);
    DBusMessage* reply = b.send_and_block(conn, msg, DBUS_TIMEOUT_USE_DEFAULT, &err);
    b.msg_unref(msg);
    std::string handle;
    if (reply) {
        DBusMessageIter it;
        if (b.iter_init(reply, &it) && b.arg_type(&it) == DBUS_TYPE_OBJECT_PATH) {
            const char* path = nullptr;
            b.get_basic(&it, &path);
            if (path) handle = path;
        }
        b.msg_unref(reply);
    } else if (b.error_is_set(&err)) {
        std::cerr << "print: " << method << ": " << (err.message ? err.message : "failed") << std::endl;
    }
    b.error_free(&err);
    return handle;
}

// Where a request with `token` will be, so its Response can be listened for
// before it's made: the sender's unique name without the colon, dots as
// underscores (the Request interface's documentation).
std::string request_path(const char* unique_name, const std::string& token) {
    std::string sender = unique_name ? unique_name + 1 : "";
    for (char& c : sender) {
        if (c == '.') c = '_';
    }
    return std::string(kPortalPath) + "/request/" + sender + "/" + token;
}

// A file for the PDF: in XDG_RUNTIME_DIR, private to the user, or /tmp.
std::string temp_pdf_path() {
    const char* dir = std::getenv("XDG_RUNTIME_DIR");
    std::string path = std::string(dir && *dir ? dir : "/tmp") + "/sink-print-XXXXXX.pdf";
    const int fd = mkstemps(path.data(), 4);
    if (fd < 0) return std::string();
    close(fd);
    return path;
}

// No portal: the PDF, at Letter size, in the default viewer, to print from
// there. It stays, for the viewer; XDG_RUNTIME_DIR goes at logout.
void open_in_viewer(const std::string& text) {
    const std::string path = temp_pdf_path();
    if (path.empty() || write_pdf(text, path, 612.0, 792.0) < 0) {
        std::cerr << "print: couldn't make a PDF to print" << std::endl;
        return;
    }
    if (!SDL_OpenURL(("file://" + path).c_str())) {
        std::cerr << "print: couldn't open " << path << ": " << SDL_GetError() << std::endl;
    }
}

void run(const std::string& text) {
    const Bus* b = bus();
    DBusConnection* conn = nullptr;
    if (b) {
        DBusError err;
        b->error_init(&err);
        conn = b->bus_get_private(DBUS_BUS_SESSION, &err);
        b->error_free(&err);
    }
    if (!conn) {
        open_in_viewer(text);
        return;
    }
    b->set_exit_on_disconnect(conn, false);

    static std::atomic<int> counter{0};
    const std::string token = "sink_print_" + std::to_string(getpid()) + "_" + std::to_string(++counter);
    const std::string handle = request_path(b->unique_name(conn), token);
    const std::string match = "type='signal',interface='org.freedesktop.portal.Request',member='Response',path='" +
                              handle + "'";
    b->add_match(conn, match.c_str(), nullptr);

    // The dialog. No parent window: the portal has no way to name a Wayland
    // one without xdg-foreign, so the dialog opens on its own.
    const std::string got = call(*b, conn, "PreparePrint", [&](DBusMessageIter* args) {
        const char* parent = "";
        const char* title = "sink";
        b->append_basic(args, DBUS_TYPE_STRING, &parent);
        b->append_basic(args, DBUS_TYPE_STRING, &title);
        append_empty_dict(*b, args);  // settings
        append_empty_dict(*b, args);  // page setup
        DBusMessageIter options;
        b->open_container(args, DBUS_TYPE_ARRAY, "{sv}", &options);
        const char* tok = token.c_str();
        append_entry(*b, &options, "handle_token", DBUS_TYPE_STRING, &tok);
        b->close_container(args, &options);
    });
    if (got.empty()) {
        b->close(conn);
        b->conn_unref(conn);
        open_in_viewer(text);
        return;
    }
    if (got != handle) {  // a portal older than 0.9 names its own request
        const std::string other = "type='signal',interface='org.freedesktop.portal.Request',member='Response',path='" +
                                  got + "'";
        b->add_match(conn, other.c_str(), nullptr);
    }
    const Chosen chosen = wait_for_response(*b, conn, got);
    if (chosen.response == 0) {
        // The paper chosen, in points; Letter if the dialog didn't say.
        double w = chosen.width_mm > 0 ? chosen.width_mm * 72.0 / 25.4 : 612.0;
        double h = chosen.height_mm > 0 ? chosen.height_mm * 72.0 / 25.4 : 792.0;
        if (chosen.landscape != (w > h)) std::swap(w, h);
        const std::string path = temp_pdf_path();
        const int fd = !path.empty() && write_pdf(text, path, w, h) > 0 ? open(path.c_str(), O_RDONLY | O_CLOEXEC) : -1;
        if (!path.empty()) unlink(path.c_str());  // the fd keeps it while it's needed
        if (fd >= 0) {
            call(*b, conn, "Print", [&](DBusMessageIter* args) {
                const char* parent = "";
                const char* title = "sink";
                b->append_basic(args, DBUS_TYPE_STRING, &parent);
                b->append_basic(args, DBUS_TYPE_STRING, &title);
                b->append_basic(args, DBUS_TYPE_UNIX_FD, &fd);
                DBusMessageIter options;
                b->open_container(args, DBUS_TYPE_ARRAY, "{sv}", &options);
                append_entry(*b, &options, "token", DBUS_TYPE_UINT32, &chosen.token);
                b->close_container(args, &options);
            });
            close(fd);
        } else {
            std::cerr << "print: couldn't make a PDF to print" << std::endl;
        }
    } else if (chosen.response == 2) {
        std::cerr << "print: the print dialog failed" << std::endl;
    }
    b->close(conn);
    b->conn_unref(conn);
}

} // namespace

int write_pdf(const std::string& text_utf8, const std::string& path, double width_pt, double height_pt) {
    const Text* t = text_libs();
    if (!t) return -1;
    void* surface = t->pdf_surface_create(path.c_str(), width_pt, height_pt);
    if (!surface || t->surface_status(surface) != 0) {
        if (surface) t->surface_destroy(surface);
        return -1;
    }
    void* cr = t->create(surface);
    t->set_source_rgb(cr, 0, 0, 0);

    // 10pt, in the PDF's own units (points), whatever Pango's resolution.
    void* font = t->font_from_string("Monospace");
    t->font_set_absolute_size(font, 10.0 * kPangoScale);
    const double margin = 72.0;  // one inch
    const double left = margin, top = margin, bottom = height_pt - margin;
    const int wrap_width = static_cast<int>((width_pt - 2 * margin) * kPangoScale);

    int pages = 1;
    double y = top;
    for (const std::string& line : lines_of(text_utf8)) {
        void* layout = t->create_layout(cr);
        t->set_font(layout, font);
        t->set_width(layout, wrap_width);
        t->set_wrap(layout, kWrapChar);
        t->set_text(layout, line.c_str(), static_cast<int>(line.size()));
        for (int i = 0; i < t->line_count(layout); ++i) {
            void* row = t->line_at(layout, i);
            Rect logical{};
            t->line_extents(row, nullptr, &logical);
            const double h = static_cast<double>(logical.height) / kPangoScale;
            if (y + h > bottom && y > top) {
                t->show_page(cr);
                ++pages;
                y = top;
            }
            t->move_to(cr, left, y - static_cast<double>(logical.y) / kPangoScale);  // to the baseline
            t->show_layout_line(cr, row);
            y += h;
        }
        t->unref(layout);
    }
    t->show_page(cr);
    t->font_free(font);
    t->destroy(cr);
    t->surface_finish(surface);
    const bool ok = t->surface_status(surface) == 0;
    t->surface_destroy(surface);
    return ok ? pages : -1;
}

void print(const std::string& text_utf8) {
    std::thread([text = text_utf8] { run(text); }).detach();
}

} // namespace print_linux

#endif
