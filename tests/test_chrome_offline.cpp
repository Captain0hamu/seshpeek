// Synthetic Chrome offline tests, isolated from all user buses and profiles.
#include "harness.hpp"

#include <gio/gio.h>

using namespace bs_test;

namespace {

const std::string kSecret = "SYNTHETIC Chrome safe storage passphrase 日本語";
const std::string kWrongSecret = "SYNTHETIC deliberately incorrect passphrase";
const int64_t kWindowsEpochSeconds = 11644473600LL;
const std::string kService = "org.freedesktop.secrets";
const std::string kServicePath = "/org/freedesktop/secrets";
const std::string kCollection = kServicePath + "/collection/synthetic";
const std::string kItem = kCollection + "/item1";
const std::string kSession = kServicePath + "/session/synthetic";

const char* kSecretXml = R"XML(
<node>
  <interface name="org.freedesktop.Secret.Service">
    <method name="ReadAlias"><arg type="s" direction="in"/><arg type="o" direction="out"/></method>
    <method name="SearchItems"><arg type="a{ss}" direction="in"/>
      <arg type="ao" direction="out"/><arg type="ao" direction="out"/></method>
    <method name="OpenSession"><arg type="s" direction="in"/><arg type="v" direction="in"/>
      <arg type="v" direction="out"/><arg type="o" direction="out"/></method>
    <method name="GetSecrets"><arg type="ao" direction="in"/><arg type="o" direction="in"/>
      <arg type="a{o(oayays)}" direction="out"/></method>
    <method name="Unlock"><arg type="ao" direction="in"/>
      <arg type="ao" direction="out"/><arg type="o" direction="out"/></method>
    <method name="CreateCollection"><arg type="a{sv}" direction="in"/><arg type="s" direction="in"/>
      <arg type="o" direction="out"/><arg type="o" direction="out"/></method>
    <property name="Collections" type="ao" access="read"/>
  </interface>
  <interface name="org.freedesktop.Secret.Collection">
    <method name="SearchItems"><arg type="a{ss}" direction="in"/><arg type="ao" direction="out"/></method>
    <method name="CreateItem"><arg type="a{sv}" direction="in"/>
      <arg type="(oayays)" direction="in"/><arg type="b" direction="in"/>
      <arg type="o" direction="out"/><arg type="o" direction="out"/></method>
    <property name="Locked" type="b" access="read"/>
    <property name="Items" type="ao" access="read"/>
    <property name="Label" type="s" access="read"/>
  </interface>
  <interface name="org.freedesktop.Secret.Item">
    <method name="GetSecret"><arg type="o" direction="in"/><arg type="(oayays)" direction="out"/></method>
    <method name="SetSecret"><arg type="(oayays)" direction="in"/></method>
    <method name="Delete"><arg type="o" direction="out"/></method>
    <property name="Locked" type="b" access="read"/>
    <property name="Attributes" type="a{ss}" access="read"/>
    <property name="Label" type="s" access="read"/>
  </interface>
  <interface name="org.freedesktop.Secret.Session"><method name="Close"/></interface>
</node>
)XML";

const char* kKWalletXml = R"XML(
<node><interface name="org.kde.KWallet">
  <method name="isEnabled"><arg type="b" direction="out"/></method>
  <method name="networkWallet"><arg type="s" direction="out"/></method>
  <method name="isOpen"><arg type="s" direction="in"/><arg type="b" direction="out"/></method>
  <method name="open"><arg type="s" direction="in"/><arg type="x" direction="in"/>
    <arg type="s" direction="in"/><arg type="i" direction="out"/></method>
  <method name="hasFolder"><arg type="i" direction="in"/><arg type="s" direction="in"/>
    <arg type="s" direction="in"/><arg type="b" direction="out"/></method>
  <method name="hasEntry"><arg type="i" direction="in"/><arg type="s" direction="in"/>
    <arg type="s" direction="in"/><arg type="s" direction="in"/><arg type="b" direction="out"/></method>
  <method name="readPassword"><arg type="i" direction="in"/><arg type="s" direction="in"/>
    <arg type="s" direction="in"/><arg type="s" direction="in"/><arg type="s" direction="out"/></method>
  <method name="close"><arg type="i" direction="in"/><arg type="b" direction="in"/>
    <arg type="s" direction="in"/><arg type="i" direction="out"/></method>
  <method name="createFolder"><arg type="i" direction="in"/><arg type="s" direction="in"/>
    <arg type="s" direction="in"/><arg type="b" direction="out"/></method>
  <method name="writePassword"><arg type="i" direction="in"/><arg type="s" direction="in"/>
    <arg type="s" direction="in"/><arg type="s" direction="in"/><arg type="s" direction="in"/>
    <arg type="i" direction="out"/></method>
</interface></node>
)XML";

std::string app_name() {
    RunResult result = run({binary_path(), "--version"}, env_current(), 10000);
    CHECK_EQ(result.code, 0);
    return split_string(trim(result.out), ' ')[0];
}

std::string current_app_name() {
    static std::string cached;
    if (cached.empty()) cached = app_name();
    return cached;
}

const char* kChromeSchema = R"SQL(
CREATE TABLE meta(key LONGVARCHAR NOT NULL UNIQUE PRIMARY KEY, value LONGVARCHAR);
CREATE TABLE cookies(
 creation_utc INTEGER NOT NULL, host_key TEXT NOT NULL, top_frame_site_key TEXT NOT NULL,
 name TEXT NOT NULL, value TEXT NOT NULL, encrypted_value BLOB NOT NULL, path TEXT NOT NULL,
 expires_utc INTEGER NOT NULL, is_secure INTEGER NOT NULL, is_httponly INTEGER NOT NULL,
 last_access_utc INTEGER NOT NULL, has_expires INTEGER NOT NULL, is_persistent INTEGER NOT NULL,
 priority INTEGER NOT NULL, samesite INTEGER NOT NULL, source_scheme INTEGER NOT NULL,
 source_port INTEGER NOT NULL, last_update_utc INTEGER NOT NULL, source_type INTEGER NOT NULL,
 has_cross_site_ancestor INTEGER NOT NULL);
CREATE UNIQUE INDEX cookies_unique_index ON cookies(
 host_key, top_frame_site_key, has_cross_site_ancestor, name, path, source_scheme, source_port);
)SQL";

const char* kLegacyV9Schema = R"SQL(
CREATE TABLE meta(key LONGVARCHAR NOT NULL UNIQUE PRIMARY KEY, value LONGVARCHAR);
CREATE TABLE cookies(
 creation_utc INTEGER NOT NULL UNIQUE PRIMARY KEY,
 host_key TEXT NOT NULL, name TEXT NOT NULL, value TEXT NOT NULL, path TEXT NOT NULL,
 expires_utc INTEGER NOT NULL, secure INTEGER NOT NULL, httponly INTEGER NOT NULL,
 last_access_utc INTEGER NOT NULL, has_expires INTEGER NOT NULL DEFAULT 1,
 persistent INTEGER NOT NULL DEFAULT 1, priority INTEGER NOT NULL DEFAULT 1,
 encrypted_value BLOB DEFAULT '', firstpartyonly INTEGER NOT NULL DEFAULT 0);
CREATE INDEX domain ON cookies(host_key);
CREATE INDEX is_transient ON cookies(persistent) WHERE persistent != 1;
)SQL";

std::string derive_key(const std::string& secret) {
    return pbkdf2_sha1(secret, "saltysalt", 1, 16);
}

std::string encrypt_value(const std::string& value, const std::string& host = "example.test",
                          int version = 24, const std::string& secret = kSecret,
                          const std::string* digest = nullptr, bool bad_padding = false) {
    std::string payload = value;
    if (version >= 24) {
        std::string raw;
        if (digest) {
            raw = *digest;
        } else {
            std::string hash = sha256_hex(host);
            for (size_t i = 0; i + 1 < hash.size(); i += 2)
                raw.push_back(static_cast<char>(std::stoi(hash.substr(i, 2), nullptr, 16)));
        }
        payload = raw + payload;
    }
    size_t pad = 16 - (payload.size() % 16);
    std::string padded = payload + std::string(pad, static_cast<char>(pad));
    if (bad_padding) padded.back() = '\0';
    return "v11" + aes128_cbc(derive_key(secret), std::string(16, ' '), padded, true, false);
}

class KeyStoreMock {
public:
    struct Call {
        std::string interface;
        std::string name;
        std::string path;
    };

    std::string provider;
    std::string state;
    std::string secret;
    std::vector<Call> calls;
    std::vector<std::string> errors;
    std::vector<GDBusMethodInvocation*> pending;
    int sessions = 0;
    bool closed = false;

    KeyStoreMock(std::string provider_name = "secret-service",
                 std::string state_name = "available",
                 std::string secret_value = kSecret)
        : provider(std::move(provider_name)), state(std::move(state_name)),
          secret(std::move(secret_value)) {
        thread = std::thread([this]() { serve(); });
        std::unique_lock<std::mutex> lock(mutex);
        condition.wait_for(lock, std::chrono::seconds(10),
                           [this]() { return ready || !errors.empty(); });
        if (!ready) {
            close();
            throw Failure(__FILE__, __LINE__, "synthetic key-store service did not initialize");
        }
        if (!errors.empty()) {
            std::string detail;
            for (const auto& error : errors) detail += error + ";";
            close();
            throw Failure(__FILE__, __LINE__,
                          "synthetic key-store service initialization failed: " + detail);
        }
    }

    ~KeyStoreMock() { close(); }

    void close() {
        if (closed) return;
        closed = true;
        if (loop) g_main_loop_quit(loop);
        if (thread.joinable()) thread.join();
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (auto* invocation : pending) {
                g_dbus_method_invocation_return_dbus_error(
                    invocation, "org.freedesktop.DBus.Error.NoReply",
                    "synthetic timeout");
                g_object_unref(invocation);
            }
            pending.clear();
        }
    }

    std::vector<std::string> items() const {
        if (state == "missing") return {};
        if (state == "ambiguous") return {kItem, kCollection + "/item2"};
        return {kItem};
    }

private:
    std::thread thread;
    std::mutex mutex;
    std::condition_variable condition;
    bool ready = false;
    GMainContext* context = nullptr;
    GMainLoop* loop = nullptr;
    GDBusConnection* connection = nullptr;

    static std::string unpack_string(GVariant* value) {
        if (!value) return {};
        if (g_variant_is_of_type(value, G_VARIANT_TYPE_STRING) ||
            g_variant_is_of_type(value, G_VARIANT_TYPE_OBJECT_PATH) ||
            g_variant_is_of_type(value, G_VARIANT_TYPE_SIGNATURE))
            return g_variant_get_string(value, nullptr);
        return {};
    }

    void add_call(const std::string& interface, const std::string& name,
                  const std::string& path) {
        std::lock_guard<std::mutex> lock(mutex);
        calls.push_back({interface, name, path});
    }

    void add_error(const std::string& error) {
        std::lock_guard<std::mutex> lock(mutex);
        errors.push_back(error);
    }

    void serve() {
        context = g_main_context_new();
        g_main_context_push_thread_default(context);
        loop = g_main_loop_new(context, FALSE);
        GError* error = nullptr;
        connection = g_dbus_connection_new_for_address_sync(
            env_get(env_current(), "DBUS_SESSION_BUS_ADDRESS").c_str(),
            static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                              G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
            nullptr, nullptr, &error);
        if (!connection) {
            add_error(std::string("connection:") + (error ? error->message : "?"));
            if (error) g_error_free(error);
            {
                std::lock_guard<std::mutex> lock(mutex);
                ready = true;
            }
            condition.notify_all();
            return;
        }
        GDBusNodeInfo* info = nullptr;
        std::string bus_name;
        std::vector<std::pair<std::string, std::vector<std::string>>> objects;
        if (provider == "secret-service") {
            info = g_dbus_node_info_new_for_xml(kSecretXml, nullptr);
            bus_name = kService;
            objects = {{kServicePath, {"org.freedesktop.Secret.Service"}},
                       {kCollection, {"org.freedesktop.Secret.Collection"}},
                       {kItem, {"org.freedesktop.Secret.Item"}},
                       {kCollection + "/item2", {"org.freedesktop.Secret.Item"}},
                       {kSession, {"org.freedesktop.Secret.Session"}}};
        } else {
            info = g_dbus_node_info_new_for_xml(kKWalletXml, nullptr);
            bus_name = "org.kde.kwalletd6";
            objects = {{"/modules/kwalletd6", {"org.kde.KWallet"}}};
        }
        for (const auto& [path, interfaces] : objects) {
            for (const auto& interface : interfaces) {
                GDBusInterfaceInfo* iface = g_dbus_node_info_lookup_interface(info, interface.c_str());
                g_dbus_connection_register_object(
                    connection, path.c_str(), iface, &vtable, this, nullptr, nullptr);
            }
        }
        GVariant* result = g_dbus_connection_call_sync(
            connection, "org.freedesktop.DBus", "/org/freedesktop/DBus",
            "org.freedesktop.DBus", "RequestName",
            g_variant_new("(su)", bus_name.c_str(), 4u), G_VARIANT_TYPE("(u)"),
            G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, nullptr);
        if (!result) {
            add_error("request-name");
        } else {
            guint32 value = 0;
            g_variant_get(result, "(u)", &value);
            g_variant_unref(result);
            if (value != 1) add_error("name-owned");
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            ready = true;
        }
        condition.notify_all();
        if (errors.empty()) g_main_loop_run(loop);
        g_dbus_connection_close_sync(connection, nullptr, nullptr);
        g_object_unref(connection);
        connection = nullptr;
        g_main_loop_unref(loop);
        loop = nullptr;
        g_dbus_node_info_unref(info);
        g_main_context_pop_thread_default(context);
        g_main_context_unref(context);
        context = nullptr;
    }

    static GVariant* get_property_cb(GDBusConnection*, const gchar*,
                                     const gchar* object_path,
                                     const gchar* interface_name,
                                     const gchar* property_name, GError**,
                                     gpointer user_data) {
        auto* self = static_cast<KeyStoreMock*>(user_data);
        self->add_call(interface_name, std::string("property:") + property_name, object_path);
        std::string path(object_path);
        if (std::string(property_name) == "Locked") {
            bool locked = self->state == "locked" ||
                          (self->state == "item-locked" &&
                           path.rfind(kCollection + "/", 0) == 0);
            return g_variant_new_boolean(locked);
        }
        if (std::string(property_name) == "Attributes") {
            GVariantBuilder builder;
            g_variant_builder_init(&builder, G_VARIANT_TYPE("a{ss}"));
            g_variant_builder_add(&builder, "{ss}", "application", "chrome");
            return g_variant_builder_end(&builder);
        }
        if (std::string(property_name) == "Label")
            return g_variant_new_string("SYNTHETIC Chrome Safe Storage");
        if (std::string(property_name) == "Items") {
            GVariantBuilder builder;
            g_variant_builder_init(&builder, G_VARIANT_TYPE("ao"));
            for (const auto& item : self->items())
                g_variant_builder_add(&builder, "o", item.c_str());
            return g_variant_builder_end(&builder);
        }
        if (std::string(property_name) == "Collections") {
            GVariantBuilder builder;
            g_variant_builder_init(&builder, G_VARIANT_TYPE("ao"));
            g_variant_builder_add(&builder, "o", kCollection.c_str());
            return g_variant_builder_end(&builder);
        }
        self->add_error(std::string("unexpected property ") + property_name);
        return nullptr;
    }

    static void return_error(GDBusMethodInvocation* invocation, const std::string&) {
        g_dbus_method_invocation_return_dbus_error(
            invocation, "org.freedesktop.DBus.Error.AccessDenied",
            ("Synthetic error must not be echoed: " + kSecret).c_str());
    }

    static std::string tuple_string(GVariant* parameters) {
        GVariant* child = g_variant_get_child_value(parameters, 0);
        std::string value = unpack_string(child);
        g_variant_unref(child);
        return value;
    }

    static void method_call_cb(GDBusConnection*, const gchar*,
                               const gchar* object_path, const gchar* interface_name,
                               const gchar* method_name, GVariant* parameters,
                               GDBusMethodInvocation* invocation, gpointer user_data) {
        auto* self = static_cast<KeyStoreMock*>(user_data);
        std::string path(object_path);
        std::string interface(interface_name);
        std::string name(method_name);
        self->add_call(interface, name, path);
        if (self->state == "timeout" && name == "ReadAlias") {
            std::lock_guard<std::mutex> lock(self->mutex);
            self->pending.push_back(G_DBUS_METHOD_INVOCATION(g_object_ref(invocation)));
            return;
        }
        if (self->state == "denied" && name != "Close" && name != "close") {
            return_error(invocation, name);
            return;
        }
        if (interface == "org.kde.KWallet") {
            self->kwallet(name, parameters, invocation);
            return;
        }
        if (name == "ReadAlias") {
            std::string alias = tuple_string(parameters);
            if (alias != "default") {
                self->add_error("unexpected collection alias");
                return_error(invocation, name);
                return;
            }
            const std::string& collection =
                self->state == "missing-collection" ? std::string("/") : kCollection;
            g_dbus_method_invocation_return_value(
                invocation, g_variant_new("(o)", collection.c_str()));
        } else if (name == "SearchItems") {
            if (self->state == "denied") return;
            // Verify scope {"application": "chrome"}.
            bool valid = false;
            GVariant* dict = g_variant_get_child_value(parameters, 0);
            GVariantIter iter;
            const gchar* key = nullptr;
            const gchar* value = nullptr;
            g_variant_iter_init(&iter, dict);
            while (g_variant_iter_next(&iter, "{&s&s}", &key, &value)) {
                if (std::string(key) == "application" && std::string(value) == "chrome")
                    valid = true;
            }
            g_variant_unref(dict);
            if (!valid) {
                self->add_error("unexpected item search scope");
                return_error(invocation, name);
                return;
            }
            auto items = self->items();
            if (interface == "org.freedesktop.Secret.Service") {
                GVariantBuilder first, second;
                g_variant_builder_init(&first, G_VARIANT_TYPE("ao"));
                g_variant_builder_init(&second, G_VARIANT_TYPE("ao"));
                for (const auto& item : items)
                    g_variant_builder_add(self->state == "locked" ? &second : &first,
                                          "o", item.c_str());
                GVariant* first_array = g_variant_builder_end(&first);
                GVariant* second_array = g_variant_builder_end(&second);
                g_dbus_method_invocation_return_value(
                    invocation, g_variant_new("(@ao@ao)", first_array, second_array));
            } else {
                GVariantBuilder array;
                g_variant_builder_init(&array, G_VARIANT_TYPE("ao"));
                for (const auto& item : items)
                    g_variant_builder_add(&array, "o", item.c_str());
                g_dbus_method_invocation_return_value(
                    invocation, g_variant_new("(@ao)", g_variant_builder_end(&array)));
            }
        } else if (name == "OpenSession") {
            GVariant* algorithm = g_variant_get_child_value(parameters, 0);
            GVariant* input = g_variant_get_child_value(parameters, 1);
            std::string algorithm_text = unpack_string(algorithm);
            std::string input_text = unpack_string(input);
            g_variant_unref(algorithm);
            g_variant_unref(input);
            if (algorithm_text != "plain" || !input_text.empty()) {
                self->add_error("unexpected session algorithm");
                return_error(invocation, name);
                return;
            }
            {
                std::lock_guard<std::mutex> lock(self->mutex);
                ++self->sessions;
            }
            GVariant* output = self->state == "malformed" ? g_variant_new_int32(42)
                                                          : g_variant_new_string("");
            g_dbus_method_invocation_return_value(
                invocation, g_variant_new("(vo)", output, kSession.c_str()));
        } else if (name == "GetSecrets" || name == "GetSecret") {
            if (self->state == "locked" || self->state == "missing" ||
                self->state == "ambiguous") {
                self->add_error("read of unavailable or ambiguous secret");
                return_error(invocation, name);
                return;
            }
            std::string session = self->state == "wrong-session" ? kSession + "/wrong" : kSession;
            std::string parameters_bytes =
                self->state == "parameters" ? "invalid-plain-parameters" : "";
            std::string value = self->state == "empty" ? "" : self->secret;
            GVariant* parameters_array = g_variant_new_fixed_array(
                G_VARIANT_TYPE_BYTE, parameters_bytes.data(),
                parameters_bytes.size(), 1);
            GVariant* value_array = g_variant_new_fixed_array(
                G_VARIANT_TYPE_BYTE, value.data(), value.size(), 1);
            GVariant* secret_tuple = g_variant_new(
                "(o@ay@ays)", session.c_str(), parameters_array, value_array,
                "text/plain; charset=utf8");
            if (name == "GetSecrets") {
                GVariant* requested = g_variant_get_child_value(parameters, 0);
                GVariant* requested_session = g_variant_get_child_value(parameters, 1);
                bool valid = std::string(unpack_string(requested_session)) == kSession &&
                             g_variant_n_children(requested) == 1;
                if (valid) {
                    GVariant* item = g_variant_get_child_value(requested, 0);
                    valid = std::string(unpack_string(item)) == kItem;
                    g_variant_unref(item);
                }
                g_variant_unref(requested);
                g_variant_unref(requested_session);
                if (!valid) {
                    self->add_error("unexpected secret request scope");
                    return_error(invocation, name);
                    return;
                }
                GVariantBuilder dict;
                g_variant_builder_init(&dict, G_VARIANT_TYPE("a{o(oayays)}"));
                g_variant_builder_add(&dict, "{o@(oayays)}", kItem.c_str(), secret_tuple);
                g_dbus_method_invocation_return_value(
                    invocation, g_variant_new("(@a{o(oayays)})",
                                              g_variant_builder_end(&dict)));
            } else {
                GVariant* requested_session = g_variant_get_child_value(parameters, 0);
                bool valid = path == kItem &&
                             std::string(unpack_string(requested_session)) == kSession;
                g_variant_unref(requested_session);
                if (!valid) {
                    self->add_error("unexpected item secret scope");
                    return_error(invocation, name);
                    return;
                }
                g_dbus_method_invocation_return_value(
                    invocation, g_variant_new("(@(oayays))", secret_tuple));
            }
        } else if (name == "Close") {
            {
                std::lock_guard<std::mutex> lock(self->mutex);
                --self->sessions;
            }
            g_dbus_method_invocation_return_value(invocation, g_variant_new("()"));
        } else {
            self->add_error("forbidden key-store operation " + name);
            return_error(invocation, name);
        }
    }

    void kwallet(const std::string& name, GVariant* parameters,
                 GDBusMethodInvocation* invocation) {
        const std::string folder = "Chrome Keys";
        const std::string entry = "Chrome Safe Storage";
        const std::string app = current_app_name();
        bool available = state != "locked" && state != "missing";
        auto fail = [&](const std::string& message) {
            add_error(message);
            return_error(invocation, name);
        };
        if (name == "isEnabled") {
            g_dbus_method_invocation_return_value(invocation, g_variant_new("(b)", TRUE));
        } else if (name == "networkWallet") {
            g_dbus_method_invocation_return_value(
                invocation, g_variant_new("(s)", "SYNTHETIC-WALLET"));
        } else if (name == "isOpen") {
            if (tuple_string(parameters) != "SYNTHETIC-WALLET") return fail("unexpected wallet");
            g_dbus_method_invocation_return_value(
                invocation, g_variant_new("(b)", state != "locked"));
        } else if (name == "open") {
            GVariant* wallet = g_variant_get_child_value(parameters, 0);
            GVariant* handle = g_variant_get_child_value(parameters, 1);
            GVariant* caller = g_variant_get_child_value(parameters, 2);
            bool valid = std::string(unpack_string(wallet)) == "SYNTHETIC-WALLET" &&
                         g_variant_get_int64(handle) == 0 && unpack_string(caller) == app;
            g_variant_unref(wallet);
            g_variant_unref(handle);
            g_variant_unref(caller);
            if (!valid) return fail("ValueError:open");
            g_dbus_method_invocation_return_value(
                invocation, g_variant_new("(i)", state == "locked" ? -1 : 17));
        } else if (name == "hasFolder" || name == "hasEntry" || name == "readPassword") {
            GVariant* handle = g_variant_get_child_value(parameters, 0);
            GVariant* folder_value = g_variant_get_child_value(parameters, 1);
            size_t last_index = g_variant_n_children(parameters) - 1;
            GVariant* caller = g_variant_get_child_value(parameters, last_index);
            bool valid = g_variant_get_int32(handle) == 17 &&
                         std::string(unpack_string(folder_value)) == folder &&
                         unpack_string(caller) == app;
            g_variant_unref(handle);
            g_variant_unref(folder_value);
            g_variant_unref(caller);
            if (valid && name != "hasFolder") {
                GVariant* entry_value = g_variant_get_child_value(parameters, 2);
                valid = std::string(unpack_string(entry_value)) == entry;
                g_variant_unref(entry_value);
            }
            if (!valid) return fail("unexpected wallet folder");
            if (name == "readPassword") {
                if (!available) return fail("read of unavailable wallet entry");
                g_dbus_method_invocation_return_value(
                    invocation, g_variant_new("(s)", secret.c_str()));
            } else {
                g_dbus_method_invocation_return_value(
                    invocation, g_variant_new("(b)", available));
            }
        } else if (name == "close") {
            GVariant* handle = g_variant_get_child_value(parameters, 0);
            GVariant* caller = g_variant_get_child_value(parameters, 2);
            bool valid = g_variant_get_int32(handle) == 17 && unpack_string(caller) == app;
            g_variant_unref(handle);
            g_variant_unref(caller);
            if (!valid) return fail("unexpected wallet handle");
            g_dbus_method_invocation_return_value(invocation, g_variant_new("(i)", 0));
        } else {
            fail("forbidden wallet mutation");
        }
    }

    static const GDBusInterfaceVTable vtable;
};

const GDBusInterfaceVTable KeyStoreMock::vtable = {
    &KeyStoreMock::method_call_cb, &KeyStoreMock::get_property_cb, nullptr, {nullptr}};

GDBusConnection* bus_connection() {
    std::string root = env_get(env_current(), "BSESS_CHROME_TEST_PRIVATE_ROOT");
    if (root.empty() || !path_is_file(fs::path(root) / "bus.conf"))
        throw Failure(__FILE__, __LINE__,
                      "refusing to contact a bus outside the isolated test harness");
    GError* error = nullptr;
    GDBusConnection* connection = g_dbus_connection_new_for_address_sync(
        env_get(env_current(), "DBUS_SESSION_BUS_ADDRESS").c_str(),
        static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                          G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
        nullptr, nullptr, &error);
    if (!connection) {
        std::string message = error ? error->message : "bus connection failed";
        if (error) g_error_free(error);
        throw Failure(__FILE__, __LINE__, message);
    }
    return connection;
}

int run_private_session(int argc, char** argv) {
    std::string root = env_get(env_current(), "BSESS_CHROME_TEST_PRIVATE_ROOT");
    if (root.empty() || !path_is_file(fs::path(root) / "bus.conf"))
        throw Failure(__FILE__, __LINE__, "missing isolated bus root");
    std::vector<std::string> args = {self_path()};
    for (int i = 2; i < argc; ++i)
        if (std::string(argv[i]) != "--private-session") args.push_back(argv[i]);
    RunResult result = run(args, env_current(), 300000);
    std::fwrite(result.out.data(), 1, result.out.size(), stdout);
    std::fwrite(result.err.data(), 1, result.err.size(), stderr);
    return result.code;
}

struct ChromeOfflineFixture {
    TempDir temp{"chrome-offline-"};
    fs::path root = temp.path();
    fs::path profile = root / "profile";
    fs::path runtime = root / "runtime";
    fs::path home = root / "home";
    Env env;
    std::vector<std::unique_ptr<KeyStoreMock>> providers;
    std::set<std::string> values;
    int version = 24;
    Sqlite db;
    fs::path db_path;

    ChromeOfflineFixture() {
        mkdir_path(profile, 0700);
        mkdir_path(runtime, 0700);
        mkdir_path(home, 0700);
        env = env_current();
        env["HOME"] = home.string();
        env["XDG_RUNTIME_DIR"] = runtime.string();
        env["XDG_CONFIG_HOME"] = (home / ".config").string();
        env["XDG_DATA_HOME"] = (home / ".local/share").string();
        env["XDG_CACHE_HOME"] = (home / ".cache").string();
        env["TMPDIR"] = runtime.string();
        for (const char* key : {"KDE_SESSION_VERSION", "KDE_FULL_SESSION", "XDG_CURRENT_DESKTOP",
                                "DESKTOP_SESSION", "GNOME_KEYRING_CONTROL",
                                "DBUS_STARTER_ADDRESS", "DBUS_STARTER_BUS_TYPE",
                                "CHROME_CONFIG_HOME", "CHROME_USER_DATA_DIR"})
            env.erase(key);
    }

    KeyStoreMock* provider(const std::string& provider_name = "secret-service",
                           const std::string& state = "available",
                           const std::string& secret = kSecret) {
        providers.push_back(
            std::make_unique<KeyStoreMock>(provider_name, state, secret));
        return providers.back().get();
    }

    Sqlite& database(int schema_version = 24, bool network = true, bool wal = false,
                     const std::string& schema = kChromeSchema) {
        version = schema_version;
        db_path = network ? profile / "Network/Cookies" : profile / "Cookies";
        mkdir_p(db_path.parent_path(), 0700);
        db.close();
        db.open(db_path);
        if (wal) {
            db.exec("PRAGMA locking_mode=EXCLUSIVE");
            db.exec("PRAGMA journal_mode=WAL");
            db.exec("PRAGMA wal_autocheckpoint=0");
        }
        db.exec(schema);
        db.exec_bind("INSERT INTO meta VALUES (?,?)",
                     {std::string("version"), std::to_string(schema_version)});
        db.exec_bind("INSERT INTO meta VALUES (?,?)",
                     {std::string("last_compatible_version"), std::to_string(schema_version)});
        return db;
    }

    void query_view(const std::string& value_sql, const std::string& from_sql) {
        database();
        db.exec("DROP TABLE cookies");
        db.exec("CREATE VIEW cookies AS SELECT 'sessionid' AS name, " + value_sql +
                " AS value, 'example.test' AS host_key, '/' AS path, X'' AS encrypted_value, "
                "0 AS expires_utc, 1 AS is_secure, 1 AS is_httponly, 0 AS has_expires, "
                "0 AS is_persistent, 1 AS samesite, '' AS top_frame_site_key, "
                "0 AS has_cross_site_ancestor FROM " + from_sql);
    }

    void slow_query_view() {
        query_view("''",
                   "(WITH RECURSIVE x(i) AS (VALUES(1) UNION ALL "
                   "SELECT i+1 FROM x WHERE i<1000000000) SELECT sum(i) FROM x)");
    }

    void insert(const std::string& name = "sessionid",
                const std::string& value = "SYNTHETIC-SESSION-ONLY",
                const std::string& host = "example.test", const std::string& path = "/",
                int secure = 1, int persistent = 0, std::optional<int64_t> expires = std::nullopt,
                const std::string& partition = "", const std::string* encrypted_override = nullptr,
                const std::string& plaintext = "") {
        int64_t expires_at =
            expires ? *expires : (persistent ? unix_time() + 3600 : 0);
        int64_t expiry =
            expires_at ? (expires_at + kWindowsEpochSeconds) * 1000000LL : 0;
        std::string encrypted = encrypted_override
                                    ? *encrypted_override
                                    : encrypt_value(value, host, version);
        values.insert(value);
        int64_t now = (unix_time() + kWindowsEpochSeconds) * 1000000LL;
        db.exec_bind(
            "INSERT INTO cookies VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
            {now, host, partition, name, plaintext,
             std::vector<unsigned char>(encrypted.begin(), encrypted.end()), path,
             expiry, static_cast<int64_t>(secure), static_cast<int64_t>(1), now,
             static_cast<int64_t>(persistent), static_cast<int64_t>(persistent),
             static_cast<int64_t>(1), static_cast<int64_t>(1),
             static_cast<int64_t>(secure ? 2 : 1),
             static_cast<int64_t>(secure ? 443 : 80), now, static_cast<int64_t>(1),
             static_cast<int64_t>(0)});
    }

    using Original = std::map<std::string, std::tuple<std::string, uint64_t, int64_t, mode_t>>;

    Original original() {
        Original result;
        for (const auto& path : rglob(profile, "*")) {
            if (!path_is_file(path)) continue;
            struct stat info {};
            ::stat(path.c_str(), &info);
            result[fs::relative(path, profile).string()] =
                {read_file(path), info.st_ino, mtime_ns(path), info.st_mode & 0777};
        }
        return result;
    }

    std::vector<std::string> command(const std::vector<std::string>& extra,
                                     const std::string& key_store = "secret-service",
                                     bool doctor = false,
                                     const std::string& url = "https://example.test/app",
                                     const std::string& flags = "-ac") {
        std::vector<std::string> args = {binary_path()};
        if (doctor) args.push_back("doctor");
        args.insert(args.end(),
                    {"-b", "chrome", "--backend", "offline", "--profile", profile.string(),
                     "--url", url, "--format", "json", "--key-store", key_store});
        if (!doctor) args.push_back(flags);
        args.insert(args.end(), extra.begin(), extra.end());
        return args;
    }

    RunResult cli(const std::vector<std::string>& extra = {},
                  const std::string& key_store = "secret-service", bool doctor = false,
                  const std::string& url = "https://example.test/app", int code = 0,
                  const Env* env_override = nullptr, const std::string& flags = "-ac",
                  int timeout_ms = 25000) {
        RunResult result = run(command(extra, key_store, doctor, url, flags),
                               env_override ? *env_override : env, timeout_ms);
        assert_cli_result(result, code);
        return result;
    }

    void assert_cli_result(const RunResult& result, int code) {
        CHECK_NOT_CONTAINS(result.out, kSecret);
        CHECK_NOT_CONTAINS(result.err, kSecret);
        CHECK_NOT_CONTAINS(result.out, kWrongSecret);
        CHECK_NOT_CONTAINS(result.err, kWrongSecret);
        for (const auto& value : values) CHECK_NOT_CONTAINS(result.err, value);
        for (const auto& service : providers) {
            if (!service->errors.empty()) {
                std::string detail;
                for (const auto& error : service->errors) detail += error + ";";
                throw Failure(__FILE__, __LINE__,
                              "mock rejected a provider API operation: " + detail);
            }
        }
        if (code < 0) {
            CHECK_NE(result.code, 0);
        } else {
            CHECK_EQ(result.code, code);
        }
        if (result.code != 0) {
            for (const auto& value : values) CHECK_NOT_CONTAINS(result.out, value);
        }
    }

    Json report(const std::vector<std::string>& extra = {},
                const std::string& key_store = "secret-service", bool doctor = false,
                const std::string& url = "https://example.test/app", int code = 0,
                const Env* env_override = nullptr, const std::string& flags = "-ac") {
        RunResult result =
            cli(extra, key_store, doctor, url, code, env_override, flags);
        Json parsed = parse_json(result.out);
        check_values(parsed.get());
        return parsed;
    }

    void check_values(json_t* node) {
        if (json_is_object(node)) {
            json_t* value = jget(node, "value");
            if (value && json_is_string(value))
                CHECK(values.count(jstr(value)) == 1);
            const char* key = nullptr;
            json_t* child = nullptr;
            void* iter = json_object_iter(node);
            while (iter) {
                key = json_object_iter_key(iter);
                child = json_object_iter_value(iter);
                (void)key;
                check_values(child);
                iter = json_object_iter_next(node, iter);
            }
        } else if (json_is_array(node)) {
            for (size_t i = 0; i < json_array_size(node); ++i)
                check_values(jat(node, i));
        }
    }

    std::map<std::string, json_t*> cookies(json_t* report_value) {
        std::map<std::string, json_t*> result;
        json_t* list = jget(report_value, "cookies");
        for (size_t i = 0; i < json_array_size(list); ++i) {
            json_t* cookie = jat(list, i);
            result[jfield(cookie, "name")] = cookie;
        }
        return result;
    }

    RunResult ux_cli(const std::string& action, const std::vector<std::string>& extra = {},
                     int code = 0, const std::string& output_format = "json") {
        auto args = command({});
        args.pop_back();  // remove -ac
        args.insert(args.begin() + 1, action);
        auto format_pos = std::find(args.begin(), args.end(), "--format");
        *(format_pos + 1) = output_format;
        args.insert(args.end(), extra.begin(), extra.end());
        RunResult result = run(args, env, 25000);
        assert_cli_result(result, code);
        return result;
    }

    void assert_provider_read(KeyStoreMock* service, size_t start = 0) {
        std::vector<std::string> methods;
        for (size_t i = start; i < service->calls.size(); ++i)
            methods.push_back(service->calls[i].name);
        if (service->provider == "secret-service") {
            for (const char* name : {"ReadAlias", "SearchItems", "OpenSession", "Close"})
                CHECK(std::find(methods.begin(), methods.end(), name) != methods.end());
            CHECK(std::find(methods.begin(), methods.end(), "GetSecrets") != methods.end() ||
                  std::find(methods.begin(), methods.end(), "GetSecret") != methods.end());
            CHECK_EQ(service->sessions, 0);
        } else {
            CHECK(std::find(methods.begin(), methods.end(), "readPassword") != methods.end());
        }
        CHECK(service->errors.empty());
    }
};

}  // namespace

TEST(chrome_offline, discovered_profile_auto_id_name_and_explicit_root) {
    ChromeOfflineFixture f;
    KeyStoreMock* provider = f.provider();
    fs::path user = f.home / ".config/google-chrome";
    mkdir_p(user, 0700);
    f.profile = user / "Default";
    mkdir_path(f.profile, 0700);
    write_file(user / "Local State",
               "{\"profile\":{\"info_cache\":{\"Default\":"
               "{\"name\":\"Synthetic discovery\"}}}}");
    f.database();
    f.insert();
    RunResult listed = run({binary_path(), "profiles", "-b", "chrome", "--backend",
                            "offline", "--json"}, f.env, 10000);
    f.assert_cli_result(listed, 0);
    std::string identity = jfield(jat(parse_json(listed.out).get(), 0), "id");
    for (const std::string selection :
         {std::string(), identity, std::string("Synthetic discovery"), user.string()}) {
        std::vector<std::string> args = {binary_path(), "cookies", "https://example.test/",
                                         "-b", "chrome", "--json", "--key-store",
                                         "secret-service"};
        if (!selection.empty()) args.insert(args.end(), {"--profile", selection});
        RunResult result = run(args, f.env, 15000);
        f.assert_cli_result(result, 0);
        CHECK_CONTAINS(result.out, "SYNTHETIC-SESSION-ONLY");
    }
    RunResult session = run({binary_path(), "session", "https://example.test/", "-b",
                             "chrome", "--json", "--key-store", "secret-service"},
                            f.env, 15000);
    f.assert_cli_result(session, 0);
    CHECK_CONTAINS(session.out, "SYNTHETIC-SESSION-ONLY");
    f.assert_provider_read(provider);
}

TEST(chrome_offline, v24_secret_service_session_and_persistent) {
    ChromeOfflineFixture f;
    KeyStoreMock* provider = f.provider();
    f.database();
    f.insert();
    int64_t expiry = unix_time() + 7200;
    f.insert("auth_token", "SYNTHETIC-PERSISTENT", "example.test", "/", 1, 1, expiry);
    auto before = f.original();
    Json report = f.report();
    auto cookies = f.cookies(report.get());
    CHECK_EQ(cookies.size(), static_cast<size_t>(2));
    CHECK_EQ(jfield(cookies["sessionid"], "value"), std::string("SYNTHETIC-SESSION-ONLY"));
    CHECK(jbool(jget(cookies["sessionid"], "session_only")));
    CHECK(!jbool(jget(cookies["auth_token"], "session_only")));
    CHECK_EQ(jdouble(jget(cookies["auth_token"], "expires")), static_cast<double>(expiry));
    CHECK_EQ(jfield(cookies["auth_token"], "value"), std::string("SYNTHETIC-PERSISTENT"));
    CHECK(f.original() == before);
    f.assert_provider_read(provider);
}

TEST(chrome_offline, v23_without_domain_digest_and_legacy_db_location) {
    ChromeOfflineFixture f;
    KeyStoreMock* provider = f.provider();
    f.database(23, false);
    f.insert("sessionid", "SYNTHETIC-LEGACY-V23");
    Json report = f.report();
    CHECK_EQ(jfield(f.cookies(report.get())["sessionid"], "value"),
             std::string("SYNTHETIC-LEGACY-V23"));
    f.assert_provider_read(provider);
}

TEST(chrome_offline, version10_with_synthetic_modern_column_adaptation) {
    ChromeOfflineFixture f;
    KeyStoreMock* provider = f.provider();
    f.database(10);
    f.insert("sessionid", "SYNTHETIC-MODERN-COLUMNS-V10");
    Json report = f.report();
    CHECK_EQ(jint(jget(jget(report.get(), "source"), "schema_version")),
             static_cast<int64_t>(10));
    CHECK_EQ(jfield(f.cookies(report.get())["sessionid"], "value"),
             std::string("SYNTHETIC-MODERN-COLUMNS-V10"));
    f.assert_provider_read(provider);
}

TEST(chrome_offline, legacy_v9_boolean_names_rejected_before_key_lookup) {
    ChromeOfflineFixture f;
    KeyStoreMock* provider = f.provider();
    f.database(9, true, false, kLegacyV9Schema);
    std::string value = "SYNTHETIC-LEGACY-SECURE-V9";
    f.values.insert(value);
    int64_t now = (unix_time() + kWindowsEpochSeconds) * 1000000LL;
    std::string encrypted = encrypt_value(value, "example.test", 9);
    f.db.exec_bind(
        "INSERT INTO cookies VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
        {now, std::string("example.test"), std::string("sessionid"), std::string(""),
         std::string("/"), now + 3600000000LL, static_cast<int64_t>(1),
         static_cast<int64_t>(1), now, static_cast<int64_t>(1), static_cast<int64_t>(1),
         static_cast<int64_t>(1),
         std::vector<unsigned char>(encrypted.begin(), encrypted.end()),
         static_cast<int64_t>(0)});
    auto before = f.original();
    for (const std::string url : {"https://example.test/app", "http://example.test/app"}) {
        f.cli({}, "secret-service", false, url, 4);
        CHECK(provider->calls.empty());
    }
    CHECK(f.original() == before);
}

TEST(chrome_offline, domain_path_secure_expiry_and_partition) {
    ChromeOfflineFixture f;
    f.provider();
    f.database();
    f.insert();
    f.insert("domain", "SYNTHETIC-DOMAIN", ".example.test");
    f.insert("path", "SYNTHETIC-PATH", "example.test", "/app");
    f.insert("partitioned", "SYNTHETIC-PARTITION", "example.test", "/", 1, 0, std::nullopt,
             "https://top.test");
    f.insert("other", "SYNTHETIC-OTHER", "unrelated.test");
    f.insert("suffix_attack", "SYNTHETIC-SUFFIX", "notexample.test");
    f.insert("wrong_path", "SYNTHETIC-WRONG-PATH", "example.test", "/apple");
    f.insert("expired", "SYNTHETIC-EXPIRED", "example.test", "/", 1, 1, unix_time() - 60);
    f.insert("plain_http", "SYNTHETIC-HTTP", "example.test", "/", 0);
    Json report = f.report();
    auto cookies = f.cookies(report.get());
    std::set<std::string> names;
    for (const auto& [name, _] : cookies) names.insert(name);
    CHECK(names == (std::set<std::string>{"sessionid", "domain", "path", "partitioned",
                                          "plain_http"}));
    CHECK(jbool(jget(cookies["sessionid"], "host_only")));
    CHECK(!jbool(jget(cookies["domain"], "host_only")));
    CHECK_EQ(jfield(jget(cookies["partitioned"], "partition"), "top_frame_site_key"),
             std::string("https://top.test"));
    CHECK(!jbool(jget(jget(cookies["partitioned"], "partition"),
                      "has_cross_site_ancestor")));
    CHECK_EQ(jfield(cookies["partitioned"], "applicability"), std::string("unknown"));
    Json http = f.report({}, "secret-service", false, "http://example.test/app");
    CHECK(f.cookies(http.get()).size() == 1);
    CHECK(f.cookies(http.get()).count("plain_http") == 1);
}

TEST(chrome_offline, fetch_candidates_does_not_mean_session_only) {
    ChromeOfflineFixture f;
    f.provider();
    f.database();
    f.insert();
    f.insert("auth_token", "SYNTHETIC-AUTH-PERSISTENT", "example.test", "/", 1, 1);
    f.insert("theme", "SYNTHETIC-PREFERENCE", "example.test", "/", 1, 1);
    Json report = f.report({}, "secret-service", false, "https://example.test/app", 0,
                           nullptr, "-sf");
    std::string encoded = dump_json(report.get());
    CHECK(json_is_array(jget(report.get(), "sessions")));
    CHECK_CONTAINS(encoded, "SYNTHETIC-SESSION-ONLY");
    CHECK_CONTAINS(encoded, "SYNTHETIC-AUTH-PERSISTENT");
    CHECK_NOT_CONTAINS(encoded, "SYNTHETIC-PREFERENCE");
}

TEST(chrome_offline, scope_filters_before_unrelated_key_lookup) {
    ChromeOfflineFixture f;
    KeyStoreMock* provider = f.provider("secret-service", "denied");
    f.database();
    f.insert("other", "SYNTHETIC-OTHER", "unrelated.test");
    f.insert("path", "SYNTHETIC-OTHER-PATH", "example.test", "/unrelated");
    f.insert("expired", "SYNTHETIC-EXPIRED", "example.test", "/", 1, 1, 1);
    f.insert("secure", "SYNTHETIC-SECURE");
    Json report = f.report({}, "secret-service", false, "http://example.test/app");
    CHECK_EQ(jint(jget(report.get(), "count")), static_cast<int64_t>(0));
    CHECK(provider->calls.empty());
}

TEST(chrome_offline, populated_metadata_and_fractional_expiry_are_preserved) {
    ChromeOfflineFixture f;
    f.database();
    std::string value = "SYNTHETIC-POPULATED-METADATA";
    std::string empty;
    f.insert("sessionid", value, ".example.test", "/app", 1, 1, 4102444800,
             "https://top.test", &empty, value);
    f.db.exec("UPDATE cookies SET expires_utc=expires_utc+250000, "
              "is_httponly=0, samesite=2, has_cross_site_ancestor=1");
    Json report = f.report();
    json_t* cookie = jat(jget(report.get(), "cookies"), 0);
    CHECK_EQ(jfield(cookie, "name"), std::string("sessionid"));
    CHECK_EQ(jfield(cookie, "value"), value);
    CHECK_EQ(jfield(cookie, "domain"), std::string(".example.test"));
    CHECK_EQ(jfield(cookie, "path"), std::string("/app"));
    CHECK(!jbool(jget(cookie, "host_only")));
    CHECK_EQ(jfield(cookie, "host_only_basis"),
             std::string("Chrome host_key leading-dot convention"));
    CHECK(jbool(jget(cookie, "secure")));
    CHECK(!jbool(jget(cookie, "http_only")));
    CHECK(!jbool(jget(cookie, "session_only")));
    CHECK(jbool(jget(cookie, "has_expires")));
    CHECK(jbool(jget(cookie, "is_persistent")));
    CHECK_EQ(jdouble(jget(cookie, "expires")), 4102444800.25);
    CHECK_EQ(jfield(cookie, "same_site"), std::string("strict"));
    CHECK_JSON_EQ(jget(cookie, "partition"),
                  parse_json("{\"top_frame_site_key\":\"https://top.test\","
                             "\"has_cross_site_ancestor\":true}").get());
    CHECK_EQ(jfield(cookie, "context"), std::string("default"));
    CHECK(json_is_null(jget(cookie, "origin_attributes")));
    CHECK_EQ(jfield(cookie, "applicability"), std::string("unknown"));
    f.ux_cli("cookies", {}, 0, "text");
}

TEST(chrome_offline, optional_storage_types_remain_unknown_not_false) {
    ChromeOfflineFixture f;
    f.database();
    std::string value = "SYNTHETIC-UNKNOWN-OPTIONAL";
    std::string empty;
    f.insert("sessionid", value, "example.test", "/", 1, 0, std::nullopt, "", &empty, value);
    f.db.exec("UPDATE cookies SET is_secure='unknown', is_httponly=2, "
              "has_expires='unknown', is_persistent=2, expires_utc='unknown', "
              "samesite=99, has_cross_site_ancestor=2");
    Json report = f.report({}, "secret-service", false, "http://example.test/app");
    json_t* cookie = jat(jget(report.get(), "cookies"), 0);
    for (const char* key : {"secure", "http_only", "has_expires", "is_persistent",
                            "session_only", "expires", "same_site"})
        CHECK(json_is_null(jget(cookie, key)));
    CHECK_JSON_EQ(jget(cookie, "partition"),
                  parse_json("{\"top_frame_site_key\":\"\","
                             "\"has_cross_site_ancestor\":null}").get());
}

TEST(chrome_offline, missing_optional_columns_and_invalid_required_text) {
    ChromeOfflineFixture f;
    KeyStoreMock* provider = f.provider("secret-service", "denied");
    f.database();
    f.db.exec("DROP TABLE cookies; CREATE TABLE cookies ("
              "name TEXT, value TEXT, host_key TEXT, path TEXT, encrypted_value BLOB)");
    std::string value = "SYNTHETIC-MINIMAL-CHROME";
    f.values.insert(value);
    f.db.exec_bind("INSERT INTO cookies VALUES (?,?,?,?,?)",
                   {std::string("minimal"), value, std::string("example.test"),
                    std::string("/"), std::vector<unsigned char>()});
    Json report = f.report();
    json_t* cookie = jat(jget(report.get(), "cookies"), 0);
    for (const char* key : {"secure", "http_only", "has_expires", "is_persistent",
                            "session_only", "expires", "same_site", "partition",
                            "origin_attributes"})
        CHECK(json_is_null(jget(cookie, key)));
    CHECK(jbool(jget(cookie, "host_only")));
    CHECK_EQ(jfield(cookie, "context"), std::string("default"));
    f.db.exec("UPDATE cookies SET name=NULL");
    f.cli({}, "secret-service", false, "https://example.test/app", 3);
    f.db.exec_bind("UPDATE cookies SET name=?",
                   {std::vector<unsigned char>{'b', 'l', 'o', 'b'}});
    f.cli({}, "secret-service", false, "https://example.test/app", 3);
    std::string nul = "nul";
    nul.push_back('\0');
    nul += "hidden";
    f.db.exec_bind("UPDATE cookies SET name=?", {nul});
    f.cli({}, "secret-service", false, "https://example.test/app", 3);
    CHECK(provider->calls.empty());
}

TEST(chrome_offline, name_and_role_filters_do_not_hide_scoped_cipher_errors) {
    ChromeOfflineFixture f;
    KeyStoreMock* provider = f.provider("secret-service", "denied");
    f.database();
    std::string unsupported = "v99synthetic";
    f.insert("theme", "SYNTHETIC-UNSUPPORTED", "example.test", "/", 1, 0, std::nullopt, "",
             &unsupported);
    f.ux_cli("cookies", {"--name", "missing"}, 4);
    f.cli({}, "secret-service", false, "https://example.test/app", 4, nullptr, "-sf");
    CHECK(provider->calls.empty());
    f.db.exec("DELETE FROM cookies");
    f.insert("theme", "SYNTHETIC-MISSING-KEY");
    f.ux_cli("cookies", {"--name", "missing"}, 5);
    CHECK(!provider->calls.empty());
}

TEST(chrome_offline, url_scope_precedes_unsupported_cipher_validation) {
    ChromeOfflineFixture f;
    KeyStoreMock* provider = f.provider("secret-service", "denied");
    f.database();
    std::string unsupported = "v99synthetic";
    f.insert("host", "SYNTHETIC-OUT-OF-SCOPE-host", "unrelated.test", "/", 1, 0,
             std::nullopt, "", &unsupported);
    f.insert("path", "SYNTHETIC-OUT-OF-SCOPE-path", "example.test", "/apple", 1, 0,
             std::nullopt, "", &unsupported);
    f.insert("expired", "SYNTHETIC-OUT-OF-SCOPE-expired", "example.test", "/", 1, 1, 1,
             "", &unsupported);
    f.insert("secure", "SYNTHETIC-OUT-OF-SCOPE-secure", "example.test", "/", 1, 0,
             std::nullopt, "", &unsupported);
    Json report = f.report({}, "secret-service", false, "http://example.test/app");
    CHECK_EQ(json_array_size(jget(report.get(), "cookies")), static_cast<size_t>(0));
    CHECK(provider->calls.empty());
}

TEST(chrome_offline, invalid_scope_does_not_access_key_store) {
    ChromeOfflineFixture f;
    KeyStoreMock* provider = f.provider("secret-service", "denied");
    f.database();
    f.insert();
    f.cli({}, "secret-service", false, "file:///SYNTHETIC-INVALID", 2);
    CHECK(provider->calls.empty());
    for (const std::optional<std::string> kde :
         {std::optional<std::string>(), std::optional<std::string>("unknown")}) {
        Env env = f.env;
        env.erase("KDE_SESSION_VERSION");
        if (kde) env["KDE_SESSION_VERSION"] = *kde;
        RunResult result = run({binary_path(), "browser", "launch", "chrome",
                                "--temporary", "--headless", "--key-store", "kwallet",
                                "--binary", "/SYNTHETIC-NOT-A-BINARY"},
                               env, 3000);
        f.assert_cli_result(result, 2);
        CHECK_CONTAINS(result.err, "KDE_SESSION_VERSION");
        CHECK(provider->calls.empty());
    }
}

TEST(chrome_offline, missing_locked_denied_and_ambiguous_secret) {
    ChromeOfflineFixture f;
    f.database();
    f.insert();
    for (const auto& [state, code] :
         std::vector<std::pair<std::string, int>>{
             {"missing", 3}, {"missing-collection", 3}, {"locked", 5},
             {"item-locked", 5}, {"denied", 5}, {"ambiguous", 3}}) {
        KeyStoreMock* provider = f.provider("secret-service", state);
        f.cli({}, "secret-service", false, "https://example.test/app", code);
        bool read_secret = false;
        for (const auto& call : provider->calls)
            if (call.name == "GetSecrets" || call.name == "GetSecret") read_secret = true;
        CHECK(!read_secret);
        provider->close();
        f.providers.pop_back();
    }
}

TEST(chrome_offline, secret_service_deadline_and_malformed_reply) {
    ChromeOfflineFixture f;
    f.database();
    f.insert();
    for (const auto& [state, code] :
         std::vector<std::pair<std::string, int>>{
             {"timeout", 6}, {"malformed", 8}, {"wrong-session", 8},
             {"parameters", 8}, {"empty", 3}}) {
        KeyStoreMock* provider = f.provider("secret-service", state);
        int64_t start = monotonic_ms();
        f.cli({"--timeout-ms", "150"}, "secret-service", false, "https://example.test/app",
              code);
        CHECK_LT(monotonic_ms() - start, static_cast<int64_t>(5000));
        if (state != "timeout") CHECK_EQ(provider->sessions, 0);
        provider->close();
        f.providers.pop_back();
    }
}

TEST(chrome_offline, no_bus_or_service_no_fallback) {
    ChromeOfflineFixture f;
    f.database();
    f.insert();
    f.cli({}, "secret-service", false, "https://example.test/app", 4);
    Env missing_bus = f.env;
    missing_bus["DBUS_SESSION_BUS_ADDRESS"] =
        "unix:path=" + (f.root / "no-session-bus").string();
    f.cli({}, "auto", false, "https://example.test/app", 4, &missing_bus);
    Env absent_bus = f.env;
    absent_bus.erase("DBUS_SESSION_BUS_ADDRESS");
    f.cli({}, "auto", false, "https://example.test/app", 4, &absent_bus);
}

TEST(chrome_offline, auto_selects_existing_secret_service_without_mutation) {
    ChromeOfflineFixture f;
    KeyStoreMock* provider = f.provider();
    f.database();
    f.insert();
    Json report = f.report({}, "auto");
    CHECK_EQ(jint(jget(report.get(), "count")), static_cast<int64_t>(1));
    f.assert_provider_read(provider);
}

TEST(chrome_offline, wrong_secret_no_other_provider_fallback) {
    ChromeOfflineFixture f;
    KeyStoreMock* provider = f.provider("secret-service", "available", kWrongSecret);
    KeyStoreMock* wallet = f.provider("kwallet");
    f.database();
    f.insert();
    f.cli({}, "secret-service", false, "https://example.test/app", 5);
    f.assert_provider_read(provider);
    CHECK(wallet->calls.empty());
}

TEST(chrome_offline, plaintext_and_encrypted_values_rejected_before_key_lookup) {
    ChromeOfflineFixture f;
    KeyStoreMock* provider = f.provider();
    KeyStoreMock* wallet = f.provider("kwallet");
    f.database();
    std::string plaintext = "SYNTHETIC-FORBIDDEN-PLAINTEXT";
    f.values.insert(plaintext);
    f.insert("sessionid", "SYNTHETIC-SESSION-ONLY", "example.test", "/", 1, 0,
             std::nullopt, "", nullptr, plaintext);
    f.cli({}, "secret-service", false, "https://example.test/app", 3);
    CHECK(provider->calls.empty());
    CHECK(wallet->calls.empty());
}

TEST(chrome_offline, bad_digest_padding_prefix_and_truncation_no_fallback) {
    ChromeOfflineFixture f;
    KeyStoreMock* provider = f.provider();
    KeyStoreMock* wallet = f.provider("kwallet");
    f.database();
    struct Case {
        std::string name;
        std::string value;
        std::string payload;
        int code;
        bool reads_key;
    };
    std::string digest(32, 'x');
    std::string bad_digest = encrypt_value("SYNTHETIC-BAD-DIGEST", "example.test", 24,
                                           kSecret, &digest);
    std::string bad_padding =
        encrypt_value("SYNTHETIC-BAD-PADDING", "example.test", 24, kSecret, nullptr, true);
    std::string valid_prefix = encrypt_value("SYNTHETIC-V10");
    std::vector<Case> cases = {
        {"digest", "SYNTHETIC-BAD-DIGEST", bad_digest, 3, true},
        {"padding", "SYNTHETIC-BAD-PADDING", bad_padding, 5, true},
        {"unknown", "SYNTHETIC-UNKNOWN-PREFIX", "v99SYNTHETIC-UNKNOWN-PREFIX", 4, false},
        {"v10", "SYNTHETIC-V10", "v10" + valid_prefix.substr(3), 4, false},
        {"v12", "SYNTHETIC-UNSUPPORTED-PORTAL", "v12SYNTHETIC-UNSUPPORTED-PORTAL", 4, false},
        {"v20", "SYNTHETIC-UNSUPPORTED-V20", "v20SYNTHETIC-UNSUPPORTED-V20", 4, false},
        {"truncated", "SYNTHETIC-TRUNCATED", "v11" + std::string(15, '\0'), 3, false},
        {"unaligned", "SYNTHETIC-UNALIGNED", "v11" + std::string(17, '\0'), 3, false},
        {"empty", "SYNTHETIC-EMPTY-CIPHER", "v11", 3, false}};
    for (const auto& item : cases) {
        f.db.exec("DELETE FROM cookies");
        f.insert("sessionid", item.value, "example.test", "/", 1, 0, std::nullopt, "",
                 &item.payload);
        size_t start = provider->calls.size();
        f.cli({}, "secret-service", false, "https://example.test/app", item.code);
        std::vector<std::string> methods;
        for (size_t i = start; i < provider->calls.size(); ++i)
            methods.push_back(provider->calls[i].name);
        if (item.reads_key) {
            f.assert_provider_read(provider, start);
            int secret_reads = 0, open_sessions = 0, closes = 0;
            for (const auto& method : methods) {
                if (method == "GetSecret" || method == "GetSecrets") ++secret_reads;
                if (method == "OpenSession") ++open_sessions;
                if (method == "Close") ++closes;
            }
            CHECK_EQ(secret_reads, 1);
            CHECK_EQ(open_sessions, 1);
            CHECK_EQ(closes, 1);
        } else {
            CHECK(methods.empty());
        }
        CHECK(wallet->calls.empty());
    }
    CHECK(provider->errors.empty());
}

TEST(chrome_offline, malformed_and_out_of_range_meta_version_before_key_lookup) {
    ChromeOfflineFixture f;
    KeyStoreMock* provider = f.provider();
    f.database();
    f.insert();
    f.db.exec("DROP TABLE meta; CREATE TABLE meta(key TEXT, value);");
    struct Case {
        std::string name;
        std::vector<SqlValue> versions;
        int code;
    };
    std::vector<Case> cases = {
        {"trailing-text", {std::string("24junk")}, 3},
        {"real", {24.5}, 3},
        {"null", {nullptr}, 3},
        {"huge-integer", {static_cast<int64_t>((1ULL << 63) - 1)}, 4},
        {"future", {static_cast<int64_t>(25)}, 4},
        {"below-supported-range", {static_cast<int64_t>(9)}, 4},
        {"duplicate", {std::string("24"), std::string("24")}, 3}};
    for (const auto& item : cases) {
        f.db.exec("DELETE FROM meta");
        for (const auto& version : item.versions)
            f.db.exec_bind("INSERT INTO meta VALUES ('version', ?)", {version});
        f.cli({}, "secret-service", false, "https://example.test/app", item.code);
        CHECK(provider->calls.empty());
    }
}

TEST(chrome_offline, future_schema_rejected_before_secret_read) {
    ChromeOfflineFixture f;
    KeyStoreMock* provider = f.provider();
    f.database(25);
    f.insert();
    f.cli({}, "secret-service", false, "https://example.test/app", 4);
    CHECK(provider->calls.empty());
}

TEST(chrome_offline, plaintext_view_expansion_exceeds_result_budget_before_key_lookup) {
    ChromeOfflineFixture f;
    KeyStoreMock* provider = f.provider();
    std::string prefix = "SYNTHETIC-LONG-PLAINTEXT-";
    std::string value = prefix + std::string(65536 - prefix.size(), 'X');
    f.values.insert(value);
    f.query_view("'" + prefix + "' || printf('%.*c'," +
                     std::to_string(65536 - prefix.size()) + ",'X')",
                 "(WITH RECURSIVE x(i) AS (VALUES(1) UNION ALL "
                 "SELECT i+1 FROM x WHERE i<1100) SELECT i FROM x)");
    CHECK_LT(path_file_size(f.db_path), static_cast<uintmax_t>(65536));
    auto before = f.original();
    f.cli({}, "secret-service", false, "https://example.test/app", 3, nullptr, "-ac", 5000);
    CHECK(provider->calls.empty());
    CHECK(f.original() == before);
    CHECK(rglob(f.runtime, "offline-*").empty());
}

TEST(chrome_offline, recursive_view_query_deadline_and_private_cleanup) {
    ChromeOfflineFixture f;
    KeyStoreMock* provider = f.provider();
    f.slow_query_view();
    auto before = f.original();
    int64_t start = monotonic_ms();
    f.cli({"--timeout-ms", "50"}, "secret-service", false, "https://example.test/app", 6,
          nullptr, "-ac", 3000);
    CHECK_LT(monotonic_ms() - start, static_cast<int64_t>(2000));
    CHECK(provider->calls.empty());
    CHECK(f.original() == before);
    CHECK(rglob(f.runtime, "offline-*").empty());
}

TEST(chrome_offline, recursive_view_query_sigint_and_private_cleanup) {
    ChromeOfflineFixture f;
    KeyStoreMock* provider = f.provider();
    f.slow_query_view();
    auto before = f.original();
    Process process = Process::spawn(
        f.command({"--timeout-ms", "10000"}), &f.env, "", true);
    try {
        int64_t deadline = monotonic_ms() + 2000;
        auto private_copy_exists = [&]() {
            for (const auto& path : rglob(f.runtime, "cookies.sqlite")) {
                if (path.parent_path().filename().string().rfind("offline-", 0) == 0)
                    return true;
            }
            return false;
        };
        while (!private_copy_exists()) {
            CHECK(!process.exited());
            CHECK_LT(monotonic_ms(), deadline);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        CHECK(!process.exited());
        int64_t start = monotonic_ms();
        process.send_signal(SIGINT);
        RunResult result = process.communicate("", 3000);
        CHECK_LT(monotonic_ms() - start, static_cast<int64_t>(2000));
        f.assert_cli_result(result, -SIGINT);
    } catch (...) {
        if (!process.exited()) process.kill_group();
        throw;
    }
    CHECK(provider->calls.empty());
    CHECK(f.original() == before);
    CHECK(rglob(f.runtime, "offline-*").empty());
}

TEST(chrome_offline, wal_private_copy_keeps_source_unchanged) {
    ChromeOfflineFixture f;
    f.provider();
    f.database(24, true, true);
    f.insert("sessionid", "SYNTHETIC-WAL-COMMITTED");
    CHECK(path_exists(fs::path(f.db_path.string() + "-wal")));
    auto before = f.original();
    Json report = f.report();
    CHECK_EQ(jfield(f.cookies(report.get())["sessionid"], "value"),
             std::string("SYNTHETIC-WAL-COMMITTED"));
    std::string source = dump_json(jget(report.get(), "source"));
    std::transform(source.begin(), source.end(), source.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    CHECK_CONTAINS(source, "copy");
    CHECK(f.original() == before);
    CHECK(rglob(f.runtime, "offline-*").empty());
}

TEST(chrome_offline, redaction_and_doctor_never_output_secrets) {
    ChromeOfflineFixture f;
    KeyStoreMock* provider = f.provider();
    f.database();
    f.insert();
    f.insert("auth_token", "SYNTHETIC-PRIVATE-TOKEN", "example.test", "/", 1, 1);
    RunResult result =
        f.cli({"--redact"}, "secret-service", false,
              "https://example.test/app?SYNTHETIC-QUERY#SYNTHETIC-FRAGMENT");
    for (const std::string& marker :
         {std::string("SYNTHETIC-SESSION-ONLY"), std::string("SYNTHETIC-PRIVATE-TOKEN"),
          f.profile.string(), std::string("SYNTHETIC-QUERY"),
          std::string("SYNTHETIC-FRAGMENT")})
        CHECK_NOT_CONTAINS(result.out, marker);
    auto before = f.original();
    std::vector<size_t> calls_before;
    for (const auto& service : f.providers) calls_before.push_back(service->calls.size());
    RunResult doctor = f.cli({}, "secret-service", true);
    for (const auto& value : f.values) CHECK_NOT_CONTAINS(doctor.out, value);
    CHECK(json_is_object(parse_json(doctor.out).get()));
    CHECK(f.original() == before);
    for (size_t i = 0; i < f.providers.size(); ++i) {
        for (size_t k = calls_before[i]; k < f.providers[i]->calls.size(); ++k) {
            const std::string& method = f.providers[i]->calls[k].name;
            CHECK(method != "OpenSession" && method != "GetSecrets" &&
                  method != "GetSecret" && method != "Unlock" && method != "open" &&
                  method != "readPassword");
        }
    }
    (void)provider;
}

TEST(chrome_offline, kwallet6_standard_read_api) {
    ChromeOfflineFixture f;
    KeyStoreMock* provider = f.provider("kwallet");
    f.database();
    f.insert("sessionid", "SYNTHETIC-KWALLET-COOKIE");
    Json report = f.report({}, "kwallet");
    CHECK_EQ(jfield(f.cookies(report.get())["sessionid"], "value"),
             std::string("SYNTHETIC-KWALLET-COOKIE"));
    f.assert_provider_read(provider);
    size_t start = provider->calls.size();
    f.cli({}, "kwallet", true);
    for (size_t i = start; i < provider->calls.size(); ++i) {
        const std::string& method = provider->calls[i].name;
        CHECK(method != "open" && method != "hasFolder" && method != "hasEntry" &&
              method != "readPassword");
    }
}

TEST(chrome_offline, kwallet_missing_locked_denied_do_not_create_or_unlock) {
    ChromeOfflineFixture f;
    f.database();
    f.insert();
    for (const auto& [state, code] :
         std::vector<std::pair<std::string, int>>{
             {"missing", 3}, {"locked", 5}, {"denied", 5}}) {
        KeyStoreMock* provider = f.provider("kwallet", state);
        f.cli({}, "kwallet", false, "https://example.test/app", code);
        for (const auto& call : provider->calls) CHECK_NE(call.name, std::string("readPassword"));
        provider->close();
        f.providers.pop_back();
    }
}

TEST(chrome_offline, bus_has_no_service_activation_directories) {
    GDBusConnection* client = bus_connection();
    GVariant* result = g_dbus_connection_call_sync(
        client, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
        "ListActivatableNames", nullptr, G_VARIANT_TYPE("(as)"),
        G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, nullptr);
    CHECK(result != nullptr);
    GVariant* names = g_variant_get_child_value(result, 0);
    GVariantIter iter;
    g_variant_iter_init(&iter, names);
    const gchar* name = nullptr;
    while (g_variant_iter_next(&iter, "&s", &name)) {
        if (name && std::string(name) != "org.freedesktop.DBus")
            throw Failure(__FILE__, __LINE__,
                          "private bus unexpectedly exposes activatable user services");
    }
    g_variant_unref(names);
    g_variant_unref(result);
    g_object_unref(client);
}

TEST(chrome_offline, crypto_round_trip_and_padding) {
    std::string value = "SYNTHETIC-CRYPTO-UNICODE-値";
    std::string encrypted = encrypt_value(value);
    std::string raw = aes128_cbc(derive_key(kSecret), std::string(16, ' '),
                                 encrypted.substr(3), false, true);
    CHECK_EQ(sha256_hex("example.test"), sha256_hex("example.test"));
    std::string host_hash = sha256_hex("example.test");
    std::string expected_hash;
    for (size_t i = 0; i + 1 < host_hash.size(); i += 2)
        expected_hash.push_back(static_cast<char>(std::stoi(host_hash.substr(i, 2), nullptr, 16)));
    CHECK_EQ(raw.substr(0, 32), expected_hash);
    CHECK_EQ(raw.substr(32), value);
    std::string key = derive_key("peanuts");
    static const char hex[] = "0123456789abcdef";
    std::string key_hex;
    for (unsigned char c : key) {
        key_hex.push_back(hex[c >> 4]);
        key_hex.push_back(hex[c & 15]);
    }
    CHECK_EQ(key_hex, std::string("fd621fe5a2b402539dfa147ca9272778"));
}

TEST(chrome_offline, secret_service_mock_standard_contract) {
    ChromeOfflineFixture f;
    KeyStoreMock* provider = f.provider();
    (void)provider;
    GDBusConnection* client = bus_connection();
    auto call = [&](const std::string& path, const std::string& interface,
                    const std::string& name, GVariant* value, const GVariantType* output) {
        GVariant* result = g_dbus_connection_call_sync(
            client, kService.c_str(), path.c_str(), interface.c_str(), name.c_str(), value,
            output, G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, nullptr);
        CHECK(result != nullptr);
        return result;
    };
    GVariant* result = call(kServicePath, "org.freedesktop.Secret.Service", "ReadAlias",
                            g_variant_new("(s)", "default"), G_VARIANT_TYPE("(o)"));
    const gchar* collection = nullptr;
    g_variant_get(result, "(&o)", &collection);
    CHECK_EQ(std::string(collection), kCollection);
    g_variant_unref(result);
    GVariantBuilder scope;
    g_variant_builder_init(&scope, G_VARIANT_TYPE("a{ss}"));
    g_variant_builder_add(&scope, "{ss}", "application", "chrome");
    result = call(kCollection, "org.freedesktop.Secret.Collection", "SearchItems",
                  g_variant_new("(a{ss})", &scope), G_VARIANT_TYPE("(ao)"));
    GVariant* items = g_variant_get_child_value(result, 0);
    CHECK_EQ(g_variant_n_children(items), static_cast<gsize>(1));
    const gchar* item = nullptr;
    g_variant_get_child(items, 0, "&o", &item);
    CHECK_EQ(std::string(item), kItem);
    g_variant_unref(items);
    g_variant_unref(result);
    result = call(kItem, "org.freedesktop.DBus.Properties", "Get",
                  g_variant_new("(ss)", "org.freedesktop.Secret.Item", "Locked"),
                  G_VARIANT_TYPE("(v)"));
    GVariant* variant = g_variant_get_child_value(result, 0);
    GVariant* inner = g_variant_get_variant(variant);
    CHECK(!g_variant_get_boolean(inner));
    g_variant_unref(inner);
    g_variant_unref(variant);
    g_variant_unref(result);
    result = call(kServicePath, "org.freedesktop.Secret.Service", "OpenSession",
                  g_variant_new("(sv)", "plain", g_variant_new_string("")),
                  G_VARIANT_TYPE("(vo)"));
    GVariant* output_variant = g_variant_get_child_value(result, 0);
    GVariant* output_inner = g_variant_get_variant(output_variant);
    CHECK(g_variant_is_of_type(output_inner, G_VARIANT_TYPE_STRING));
    CHECK_EQ(std::string(g_variant_get_string(output_inner, nullptr)), std::string(""));
    g_variant_unref(output_inner);
    g_variant_unref(output_variant);
    GVariant* session_value = g_variant_get_child_value(result, 1);
    CHECK_EQ(std::string(g_variant_get_string(session_value, nullptr)), kSession);
    g_variant_unref(session_value);
    g_variant_unref(result);
    GVariantBuilder items_builder;
    g_variant_builder_init(&items_builder, G_VARIANT_TYPE("ao"));
    g_variant_builder_add(&items_builder, "o", kItem.c_str());
    result = call(kServicePath, "org.freedesktop.Secret.Service", "GetSecrets",
                  g_variant_new("(aoo)", &items_builder, kSession.c_str()),
                  G_VARIANT_TYPE("(a{o(oayays)})"));
    GVariant* dict = g_variant_get_child_value(result, 0);
    GVariant* secret = g_variant_lookup_value(dict, kItem.c_str(),
                                              G_VARIANT_TYPE("(oayays)"));
    CHECK(secret != nullptr);
    const gchar* secret_session = nullptr;
    GVariant* secret_parameters = nullptr;
    GVariant* secret_value = nullptr;
    const gchar* content_type = nullptr;
    g_variant_get(secret, "(&o@ay@ay&s)", &secret_session, &secret_parameters,
                  &secret_value, &content_type);
    CHECK_EQ(std::string(secret_session ? secret_session : ""), kSession);
    CHECK_EQ(std::string(content_type ? content_type : ""),
             std::string("text/plain; charset=utf8"));
    gsize value_size = 0;
    const guchar* value_data =
        static_cast<const guchar*>(g_variant_get_fixed_array(secret_value, &value_size, 1));
    CHECK_EQ(std::string(reinterpret_cast<const char*>(value_data), value_size), kSecret);
    g_variant_unref(secret_parameters);
    g_variant_unref(secret_value);
    g_variant_unref(secret);
    g_variant_unref(dict);
    g_variant_unref(result);
    result = call(kSession, "org.freedesktop.Secret.Session", "Close", g_variant_new("()"),
                  G_VARIANT_TYPE("()"));
    g_variant_unref(result);
    CHECK_EQ(provider->sessions, 0);
    CHECK(provider->errors.empty());
    g_object_unref(client);
}

TEST(chrome_offline, kwallet_mock_standard_contract_and_caller_identity) {
    ChromeOfflineFixture f;
    KeyStoreMock* provider = f.provider("kwallet");
    (void)provider;
    GDBusConnection* client = bus_connection();
    auto call = [&](const std::string& name, GVariant* value, const GVariantType* output) {
        GVariant* result = g_dbus_connection_call_sync(
            client, "org.kde.kwalletd6", "/modules/kwalletd6", "org.kde.KWallet",
            name.c_str(), value, output, G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, nullptr);
        CHECK(result != nullptr);
        return result;
    };
    std::string app = current_app_name();
    GVariant* result = call("isEnabled", nullptr, G_VARIANT_TYPE("(b)"));
    gboolean enabled = FALSE;
    g_variant_get(result, "(b)", &enabled);
    CHECK(enabled);
    g_variant_unref(result);
    result = call("networkWallet", nullptr, G_VARIANT_TYPE("(s)"));
    const gchar* wallet = nullptr;
    g_variant_get(result, "(&s)", &wallet);
    CHECK_EQ(std::string(wallet), std::string("SYNTHETIC-WALLET"));
    g_variant_unref(result);
    result = call("isOpen", g_variant_new("(s)", "SYNTHETIC-WALLET"), G_VARIANT_TYPE("(b)"));
    gboolean open = FALSE;
    g_variant_get(result, "(b)", &open);
    CHECK(open);
    g_variant_unref(result);
    result = call("open", g_variant_new("(sxs)", "SYNTHETIC-WALLET",
                                        static_cast<gint64>(0), app.c_str()),
                  G_VARIANT_TYPE("(i)"));
    gint32 handle = 0;
    g_variant_get(result, "(i)", &handle);
    CHECK_EQ(handle, 17);
    g_variant_unref(result);
    result = call("hasFolder", g_variant_new("(iss)", 17, "Chrome Keys", app.c_str()),
                  G_VARIANT_TYPE("(b)"));
    gboolean has_folder = FALSE;
    g_variant_get(result, "(b)", &has_folder);
    CHECK(has_folder);
    g_variant_unref(result);
    result = call("hasEntry", g_variant_new("(isss)", 17, "Chrome Keys",
                                            "Chrome Safe Storage", app.c_str()),
                  G_VARIANT_TYPE("(b)"));
    gboolean has_entry = FALSE;
    g_variant_get(result, "(b)", &has_entry);
    CHECK(has_entry);
    g_variant_unref(result);
    result = call("readPassword", g_variant_new("(isss)", 17, "Chrome Keys",
                                                "Chrome Safe Storage", app.c_str()),
                  G_VARIANT_TYPE("(s)"));
    const gchar* secret = nullptr;
    g_variant_get(result, "(&s)", &secret);
    CHECK_EQ(std::string(secret), kSecret);
    g_variant_unref(result);
    result = call("close", g_variant_new("(ibs)", 17, FALSE, app.c_str()),
                  G_VARIANT_TYPE("(i)"));
    gint32 closed = -1;
    g_variant_get(result, "(i)", &closed);
    CHECK_EQ(closed, 0);
    g_variant_unref(result);
    CHECK(provider->errors.empty());
    GVariant* bad = g_dbus_connection_call_sync(
        client, "org.kde.kwalletd6", "/modules/kwalletd6", "org.kde.KWallet",
        "open", g_variant_new("(sxs)", "SYNTHETIC-WALLET", static_cast<gint64>(0), "Chrome"),
        G_VARIANT_TYPE("(i)"), G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, nullptr);
    CHECK(bad == nullptr);
    CHECK(!provider->errors.empty());
    g_object_unref(client);
}

int main(int argc, char** argv) {
    self_path() = absolute_path(argv[0]);
    if (argc > 1 && std::string(argv[1]) == "--private-session") {
        if (argc > 2) binary_path() = absolute_path(argv[2]);
        return run_private_session(argc, argv);
    }
    if (argc > 1) binary_path() = absolute_path(argv[1]);
    if (env_get(env_current(), "BSESS_CHROME_TEST_PRIVATE_ROOT").empty()) {
        auto executable = which("dbus-run-session");
        if (!executable)
            throw Failure(__FILE__, __LINE__,
                          "dbus-run-session is required; run inside nix develop");
        TempDir temp("chrome-test-bus-");
        fs::path root = temp.path();
        fs::path home = root / "home";
        fs::path runtime = root / "runtime";
        mkdir_path(home, 0700);
        mkdir_path(runtime, 0700);
        fs::path config = root / "bus.conf";
        write_file(config,
                   "<!DOCTYPE busconfig PUBLIC \"-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN\" "
                   "\"http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd\">\n"
                   "<busconfig><type>session</type><listen>unix:tmpdir=" +
                       runtime.string() +
                       "</listen><auth>EXTERNAL</auth><policy context=\"default\">"
                       "<allow send_destination=\"*\"/><allow receive_sender=\"*\"/>"
                       "<allow own=\"*\"/></policy></busconfig>\n");
        Env env = env_current();
        env["HOME"] = home.string();
        env["XDG_RUNTIME_DIR"] = runtime.string();
        env["XDG_CONFIG_HOME"] = (home / ".config").string();
        env["XDG_DATA_HOME"] = (home / ".local/share").string();
        env["XDG_CACHE_HOME"] = (home / ".cache").string();
        env["TMPDIR"] = runtime.string();
        env["BSESS_CHROME_TEST_PRIVATE_ROOT"] = root.string();
        env["DBUS_SYSTEM_BUS_ADDRESS"] = "unix:path=" + (root / "no-system-bus").string();
        for (const char* key : {"DBUS_SESSION_BUS_ADDRESS", "DBUS_STARTER_ADDRESS",
                                "DBUS_STARTER_BUS_TYPE"})
            env.erase(key);
        std::vector<std::string> args = {*executable, "--config-file", config.string(),
                                         "--", self_path(), "--private-session"};
        for (int i = 1; i < argc; ++i) args.push_back(argv[i]);
        RunResult result = run(args, env, 300000);
        std::fwrite(result.out.data(), 1, result.out.size(), stdout);
        std::fwrite(result.err.data(), 1, result.err.size(), stderr);
        return result.code;
    }
    std::string filter = argc > 2 ? argv[2] : "";
    return run_all(filter);
}
