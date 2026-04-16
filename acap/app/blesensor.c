/*
 * BLE environmental sensor client as an Axis ACAP.
 *
 * Talks to BlueZ over the system D-Bus to scan for devices advertising the
 * Environmental Sensing (0x181A) or Health Thermometer (0x1809) GATT services,
 * logs the devices it sees, auto-connects to the first one, then reads and
 * subscribes to temperature/humidity characteristics.
 *
 * ACAPs are headless services, so "let the user connect to it" is realised by
 * logging discovered devices (visible under System log in the camera UI) and
 * auto-connecting to the first sensor. The target device can be pinned via
 * the BLESENSOR_TARGET_ADDRESS environment variable.
 */

#include <gio/gio.h>
#include <glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>

#define APP_NAME "blesensor"

#define BLUEZ_BUS "org.bluez"
#define ADAPTER_PATH "/org/bluez/hci0"
#define ADAPTER_IFACE "org.bluez.Adapter1"
#define DEVICE_IFACE "org.bluez.Device1"
#define GATT_SERVICE_IFACE "org.bluez.GattService1"
#define GATT_CHR_IFACE "org.bluez.GattCharacteristic1"
#define PROPS_IFACE "org.freedesktop.DBus.Properties"
#define OM_IFACE "org.freedesktop.DBus.ObjectManager"

#define ENV_SENSING_UUID       "0000181a-0000-1000-8000-00805f9b34fb"
#define HEALTH_THERMOMETER_UUID "00001809-0000-1000-8000-00805f9b34fb"
#define TEMPERATURE_UUID       "00002a6e-0000-1000-8000-00805f9b34fb"
#define HUMIDITY_UUID          "00002a6f-0000-1000-8000-00805f9b34fb"
#define TEMP_MEAS_UUID         "00002a1c-0000-1000-8000-00805f9b34fb"

static GDBusConnection *s_bus;
static GMainLoop *s_loop;
static gchar *s_target_path;      /* device object path once connected */
static gchar *s_target_address;   /* optional pin from env */

typedef enum { ST_IDLE, ST_CONNECTING, ST_CONNECTED } state_t;
static state_t s_state = ST_IDLE;

static void logmsg(int level, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
static void logmsg(int level, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char buf[512];
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    syslog(level, "%s", buf);
    fprintf(stderr, "[%s] %s\n", APP_NAME, buf);
}

#define LOGI(...) logmsg(LOG_INFO,    __VA_ARGS__)
#define LOGW(...) logmsg(LOG_WARNING, __VA_ARGS__)
#define LOGE(...) logmsg(LOG_ERR,     __VA_ARGS__)

/* ---------------------------------------------------- data decoders */

static void decode_env_temperature(const guint8 *data, gsize len) {
    if (len < 2) return;
    gint16 raw = (gint16)(data[0] | (data[1] << 8));
    LOGI("temperature: %.2f C", raw / 100.0);
}

static void decode_env_humidity(const guint8 *data, gsize len) {
    if (len < 2) return;
    guint16 raw = (guint16)(data[0] | (data[1] << 8));
    LOGI("humidity:    %.2f %%", raw / 100.0);
}

static double ieee11073_float(const guint8 *data) {
    gint32 mantissa = (gint32)(data[0] | (data[1] << 8) | (data[2] << 16));
    if (mantissa & 0x00800000) mantissa |= (gint32)0xFF000000;
    gint8 exponent = (gint8)data[3];
    double r = (double)mantissa;
    int n = exponent >= 0 ? exponent : -exponent;
    for (int i = 0; i < n; i++) r = exponent >= 0 ? r * 10.0 : r / 10.0;
    return r;
}

static void decode_thermometer(const guint8 *data, gsize len) {
    if (len < 5) return;
    guint8 flags = data[0];
    double v = ieee11073_float(data + 1);
    double c = (flags & 0x01) ? (v - 32.0) * (5.0 / 9.0) : v;
    LOGI("temperature: %.2f C (thermometer)", c);
}

/* ---------------------------------------------------- D-Bus helpers */

static GVariant *call_sync(const char *path, const char *iface,
                           const char *method, GVariant *params) {
    GError *err = NULL;
    GVariant *r = g_dbus_connection_call_sync(
        s_bus, BLUEZ_BUS, path, iface, method, params, NULL,
        G_DBUS_CALL_FLAGS_NONE, 10000, NULL, &err);
    if (err) {
        LOGW("%s.%s on %s failed: %s", iface, method, path, err->message);
        g_error_free(err);
    }
    return r;
}

static gboolean set_property(const char *path, const char *iface,
                             const char *name, GVariant *value) {
    GVariant *r = call_sync(path, PROPS_IFACE, "Set",
        g_variant_new("(ssv)", iface, name, value));
    if (r) { g_variant_unref(r); return TRUE; }
    return FALSE;
}

static GVariant *get_property(const char *path, const char *iface,
                              const char *name) {
    GVariant *r = call_sync(path, PROPS_IFACE, "Get",
        g_variant_new("(ss)", iface, name));
    if (!r) return NULL;
    GVariant *inner;
    g_variant_get(r, "(v)", &inner);
    g_variant_unref(r);
    return inner;
}

/* ---------------------------------------------------- adapter control */

static gboolean power_on_adapter(void) {
    if (!set_property(ADAPTER_PATH, ADAPTER_IFACE, "Powered",
                      g_variant_new_boolean(TRUE))) {
        LOGE("failed to power on adapter at %s", ADAPTER_PATH);
        return FALSE;
    }
    LOGI("adapter %s powered on", ADAPTER_PATH);
    return TRUE;
}

static void set_discovery_filter(void) {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    const char *uuids[] = { ENV_SENSING_UUID, HEALTH_THERMOMETER_UUID, NULL };
    g_variant_builder_add(&b, "{sv}", "UUIDs",
                          g_variant_new_strv(uuids, -1));
    g_variant_builder_add(&b, "{sv}", "Transport",
                          g_variant_new_string("le"));
    g_variant_builder_add(&b, "{sv}", "DuplicateData",
                          g_variant_new_boolean(FALSE));
    GVariant *filter = g_variant_builder_end(&b);
    GVariant *r = call_sync(ADAPTER_PATH, ADAPTER_IFACE,
                            "SetDiscoveryFilter",
                            g_variant_new_tuple(&filter, 1));
    if (r) g_variant_unref(r);
}

static void start_discovery(void) {
    GVariant *r = call_sync(ADAPTER_PATH, ADAPTER_IFACE,
                            "StartDiscovery", NULL);
    if (r) { g_variant_unref(r); LOGI("discovery started"); }
}

/* ---------------------------------------------------- device handling */

static gboolean device_advertises_sensor(GVariant *device_props) {
    GVariant *uuids = g_variant_lookup_value(device_props, "UUIDs",
                                             G_VARIANT_TYPE_STRING_ARRAY);
    if (!uuids) return FALSE;
    gsize n = g_variant_n_children(uuids);
    gboolean match = FALSE;
    for (gsize i = 0; i < n && !match; i++) {
        const char *u;
        g_variant_get_child(uuids, i, "&s", &u);
        if (g_ascii_strcasecmp(u, ENV_SENSING_UUID) == 0 ||
            g_ascii_strcasecmp(u, HEALTH_THERMOMETER_UUID) == 0) {
            match = TRUE;
        }
    }
    g_variant_unref(uuids);
    return match;
}

static gchar *device_lookup_string(GVariant *props, const char *key) {
    GVariant *v = g_variant_lookup_value(props, key, G_VARIANT_TYPE_STRING);
    if (!v) return NULL;
    gchar *s = g_variant_dup_string(v, NULL);
    g_variant_unref(v);
    return s;
}

static void start_connect(const char *device_path) {
    LOGI("connecting to %s", device_path);
    s_state = ST_CONNECTING;
    g_free(s_target_path);
    s_target_path = g_strdup(device_path);
    g_dbus_connection_call(
        s_bus, BLUEZ_BUS, device_path, DEVICE_IFACE,
        "Connect", NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 30000, NULL,
        NULL, NULL);
}

static void consider_device(const char *path, GVariant *props) {
    gchar *addr = device_lookup_string(props, "Address");
    gchar *name = device_lookup_string(props, "Name");
    if (!addr) { g_free(name); return; }

    if (!device_advertises_sensor(props)) {
        g_free(addr); g_free(name);
        return;
    }

    LOGI("sensor device: %s (%s) at %s", name ? name : "(unnamed)", addr, path);

    if (s_state == ST_IDLE) {
        gboolean pick = TRUE;
        if (s_target_address) {
            pick = (g_ascii_strcasecmp(addr, s_target_address) == 0);
        }
        if (pick) start_connect(path);
    }

    g_free(addr);
    g_free(name);
}

/* ---------------------------------------------------- characteristics */

static const char *classify_uuid(const char *uuid) {
    if (g_ascii_strcasecmp(uuid, TEMPERATURE_UUID) == 0) return "temperature";
    if (g_ascii_strcasecmp(uuid, HUMIDITY_UUID) == 0)    return "humidity";
    if (g_ascii_strcasecmp(uuid, TEMP_MEAS_UUID) == 0)   return "thermometer";
    return NULL;
}

static void dispatch_value(const char *kind, const guint8 *data, gsize len) {
    if (strcmp(kind, "temperature") == 0)       decode_env_temperature(data, len);
    else if (strcmp(kind, "humidity") == 0)     decode_env_humidity(data, len);
    else if (strcmp(kind, "thermometer") == 0)  decode_thermometer(data, len);
}

static void on_chr_value_bytes(GVariant *value, const char *kind) {
    gsize len;
    gconstpointer data = g_variant_get_fixed_array(value, &len, sizeof(guint8));
    dispatch_value(kind, (const guint8 *)data, len);
}

static void read_and_subscribe_chr(const char *path, const char *uuid) {
    const char *kind = classify_uuid(uuid);
    if (!kind) return;
    LOGI("binding %s characteristic at %s", kind, path);

    GVariant *r = call_sync(path, GATT_CHR_IFACE, "ReadValue",
        g_variant_new("(a{sv})", NULL));
    if (r) {
        GVariant *bytes;
        g_variant_get(r, "(@ay)", &bytes);
        on_chr_value_bytes(bytes, kind);
        g_variant_unref(bytes);
        g_variant_unref(r);
    }

    GVariant *nr = call_sync(path, GATT_CHR_IFACE, "StartNotify", NULL);
    if (nr) g_variant_unref(nr);
}

static void scan_characteristics_for_device(void) {
    GError *err = NULL;
    GVariant *r = g_dbus_connection_call_sync(
        s_bus, BLUEZ_BUS, "/", OM_IFACE, "GetManagedObjects",
        NULL, G_VARIANT_TYPE("(a{oa{sa{sv}}})"),
        G_DBUS_CALL_FLAGS_NONE, 10000, NULL, &err);
    if (!r) {
        LOGE("GetManagedObjects: %s", err ? err->message : "?");
        if (err) g_error_free(err);
        return;
    }

    GVariantIter *objects;
    g_variant_get(r, "(a{oa{sa{sv}}})", &objects);
    const gchar *path;
    GVariantIter *ifaces;
    while (g_variant_iter_next(objects, "{&oa{sa{sv}}}", &path, &ifaces)) {
        if (g_str_has_prefix(path, s_target_path)) {
            const gchar *ifname;
            GVariant *props;
            while (g_variant_iter_next(ifaces, "{&s@a{sv}}", &ifname, &props)) {
                if (g_strcmp0(ifname, GATT_CHR_IFACE) == 0) {
                    gchar *uuid = device_lookup_string(props, "UUID");
                    if (uuid && classify_uuid(uuid)) {
                        read_and_subscribe_chr(path, uuid);
                    }
                    g_free(uuid);
                }
                g_variant_unref(props);
            }
        }
        g_variant_iter_free(ifaces);
    }
    g_variant_iter_free(objects);
    g_variant_unref(r);
}

/* ---------------------------------------------------- signal handlers */

static void on_interfaces_added(GDBusConnection *conn, const gchar *sender,
                                const gchar *object_path, const gchar *iname,
                                const gchar *signal_name, GVariant *params,
                                gpointer user_data) {
    (void)conn; (void)sender; (void)object_path; (void)iname;
    (void)signal_name; (void)user_data;
    const gchar *path;
    GVariantIter *ifaces;
    g_variant_get(params, "(&oa{sa{sv}})", &path, &ifaces);

    const gchar *ifname;
    GVariant *props;
    while (g_variant_iter_next(ifaces, "{&s@a{sv}}", &ifname, &props)) {
        if (g_strcmp0(ifname, DEVICE_IFACE) == 0) {
            consider_device(path, props);
        } else if (g_strcmp0(ifname, GATT_CHR_IFACE) == 0 &&
                   s_target_path && g_str_has_prefix(path, s_target_path)) {
            gchar *uuid = device_lookup_string(props, "UUID");
            if (uuid && classify_uuid(uuid)) read_and_subscribe_chr(path, uuid);
            g_free(uuid);
        }
        g_variant_unref(props);
    }
    g_variant_iter_free(ifaces);
}

static void on_properties_changed(GDBusConnection *conn, const gchar *sender,
                                  const gchar *object_path, const gchar *iname,
                                  const gchar *signal_name, GVariant *params,
                                  gpointer user_data) {
    (void)conn; (void)sender; (void)iname;
    (void)signal_name; (void)user_data;
    const gchar *iface;
    GVariantIter *changed;
    GVariantIter *invalidated;
    g_variant_get(params, "(&sa{sv}as)", &iface, &changed, &invalidated);

    if (g_strcmp0(iface, DEVICE_IFACE) == 0 &&
        s_target_path && g_strcmp0(object_path, s_target_path) == 0) {
        const gchar *key;
        GVariant *val;
        while (g_variant_iter_next(changed, "{&sv}", &key, &val)) {
            if (g_strcmp0(key, "Connected") == 0) {
                gboolean c = g_variant_get_boolean(val);
                LOGI("device %s: connected=%d", s_target_path, c);
                if (!c) s_state = ST_IDLE;
            } else if (g_strcmp0(key, "ServicesResolved") == 0) {
                gboolean sr = g_variant_get_boolean(val);
                LOGI("device %s: services_resolved=%d", s_target_path, sr);
                if (sr) {
                    s_state = ST_CONNECTED;
                    scan_characteristics_for_device();
                }
            }
            g_variant_unref(val);
        }
    } else if (g_strcmp0(iface, GATT_CHR_IFACE) == 0 &&
               s_target_path && g_str_has_prefix(object_path, s_target_path)) {
        const gchar *key;
        GVariant *val;
        while (g_variant_iter_next(changed, "{&sv}", &key, &val)) {
            if (g_strcmp0(key, "Value") == 0) {
                GVariant *uuid_v = get_property(object_path, GATT_CHR_IFACE, "UUID");
                if (uuid_v) {
                    const char *u = g_variant_get_string(uuid_v, NULL);
                    const char *kind = classify_uuid(u);
                    if (kind) on_chr_value_bytes(val, kind);
                    g_variant_unref(uuid_v);
                }
            }
            g_variant_unref(val);
        }
    }

    g_variant_iter_free(changed);
    g_variant_iter_free(invalidated);
}

/* ---------------------------------------------------- bootstrap */

static void enumerate_existing(void) {
    GError *err = NULL;
    GVariant *r = g_dbus_connection_call_sync(
        s_bus, BLUEZ_BUS, "/", OM_IFACE, "GetManagedObjects",
        NULL, G_VARIANT_TYPE("(a{oa{sa{sv}}})"),
        G_DBUS_CALL_FLAGS_NONE, 10000, NULL, &err);
    if (!r) {
        LOGE("GetManagedObjects: %s", err ? err->message : "?");
        if (err) g_error_free(err);
        return;
    }
    GVariantIter *objs;
    g_variant_get(r, "(a{oa{sa{sv}}})", &objs);
    const gchar *path;
    GVariantIter *ifaces;
    while (g_variant_iter_next(objs, "{&oa{sa{sv}}}", &path, &ifaces)) {
        const gchar *ifname;
        GVariant *props;
        while (g_variant_iter_next(ifaces, "{&s@a{sv}}", &ifname, &props)) {
            if (g_strcmp0(ifname, DEVICE_IFACE) == 0) consider_device(path, props);
            g_variant_unref(props);
        }
        g_variant_iter_free(ifaces);
    }
    g_variant_iter_free(objs);
    g_variant_unref(r);
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    openlog(APP_NAME, LOG_PID | LOG_CONS, LOG_USER);
    LOGI("starting %s", APP_NAME);

    const char *pin = g_getenv("BLESENSOR_TARGET_ADDRESS");
    if (pin && *pin) {
        s_target_address = g_strdup(pin);
        LOGI("pinned to device address %s", s_target_address);
    }

    GError *err = NULL;
    s_bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &err);
    if (!s_bus) {
        LOGE("system bus: %s", err ? err->message : "?");
        return 1;
    }

    g_dbus_connection_signal_subscribe(
        s_bus, BLUEZ_BUS, OM_IFACE, "InterfacesAdded", "/", NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, on_interfaces_added, NULL, NULL);
    g_dbus_connection_signal_subscribe(
        s_bus, BLUEZ_BUS, PROPS_IFACE, "PropertiesChanged", NULL, NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, on_properties_changed, NULL, NULL);

    if (!power_on_adapter()) return 2;
    set_discovery_filter();
    enumerate_existing();
    start_discovery();

    s_loop = g_main_loop_new(NULL, FALSE);
    g_main_loop_run(s_loop);
    return 0;
}
