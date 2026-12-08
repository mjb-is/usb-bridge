// Home Assistant entities over MQTT discovery (opt in). The ESP publishes
// one retained discovery config per entity under homeassistant/... and one
// JSON state message under usb-bridge/<id>/state, with usb-bridge/<id>/status
// (online, or offline as the last will) for availability. Buttons publish
// to usb-bridge/<id>/cmd. Nothing secret goes out: the pairing code button
// makes a code that only the ESP's own page shows.
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_tls.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "mqtt_client.h"
#include "mbedtls/x509.h"
#include "mbedtls/x509_crt.h"
#include "nvs.h"

static const char *TAG = "usb-bridge";

// Entities published: 6 fixed, 4 peers, 3 for each of up to 16 devices
// (plugged in and seen before).
#define MAX_OBJ 64
#define TOPIC_LEN 112

static ha_cfg_t cfg;
static esp_mqtt_client_handle_t client;
static volatile int connected, reload, fresh; // fresh: (re)connected, publish everything
static char node_id[32];       // usbbridge_xxxxxx
static char t_state[64], t_avail[64], t_cmd[64];
static char status_text[256] = "off";
// Discovery topics published (to remove ones that went) and the list being
// built: on the heap (PSRAM), allocated only while MQTT is on, to keep
// internal RAM free.
static char (*published)[TOPIC_LEN];
static char (*seen)[TOPIC_LEN];
static int npublished;
static char *last_state;       // the last state message sent (heap)
static int64_t last_state_at;
// Settings, kept while the client runs (it does not copy them).
static char s_uri[128], s_user[64], s_pass[96];

static char cert_why[160]; // the probe's answer for this setting, so it runs once
static char last_why[160]; // why the last TLS attempt failed (the error event comes before the disconnect)
static char *s_ca; // the pasted CA (PEM) while a client uses it; the client does not copy it

static int64_t now_s(void) { return esp_timer_get_time() / 1000000; }

// The pasted CA certificate from NVS, NUL terminated, or NULL.
static char *load_ca(void)
{
    nvs_handle_t h;
    size_t n = 0;
    char *pem = NULL;
    if (nvs_open(UBWEB_NVS, NVS_READONLY, &h) != ESP_OK) {
        return NULL;
    }
    if (nvs_get_blob(h, "mqtt_ca", NULL, &n) == ESP_OK && n > 1 && (pem = malloc(n + 1)) != NULL) {
        if (nvs_get_blob(h, "mqtt_ca", pem, &n) != ESP_OK) {
            free(pem);
            pem = NULL;
        } else {
            pem[n] = 0;
        }
    }
    nvs_close(h);
    return pem;
}

// A probe after a failed certificate check: connect to the broker with the
// same trust but without the name check. True when that works, meaning the
// certificate is good and only the name in the address is not in it. The
// probe sends nothing and the real connection never skips any check.
static int name_is_the_problem(void)
{
    char host[96];
    const char *p = s_uri + 8; // after mqtts://
    size_t n = strcspn(p, ":/");
    int port = 8883;
    if (n == 0 || n >= sizeof(host)) {
        return 0;
    }
    memcpy(host, p, n);
    host[n] = 0;
    if (p[n] == ':') {
        port = atoi(p + n + 1);
    }
    esp_tls_cfg_t tc = {0};
    if (s_ca) {
        tc.cacert_buf = (const unsigned char *)s_ca;
        tc.cacert_bytes = strlen(s_ca) + 1;
    } else {
        tc.crt_bundle_attach = esp_crt_bundle_attach;
    }
    tc.skip_common_name = true;
    tc.timeout_ms = 6000;
    esp_tls_t *t = esp_tls_init();
    if (t == NULL) {
        return 0;
    }
    int ok = esp_tls_conn_new_sync(host, (int)n, port, &tc, t) == 1;
    esp_tls_conn_destroy(t);
    return ok;
}

// The reason a TLS connection to the broker failed, in words: the
// certificate checks first (they say what to change), then the handshake.
static void tls_error_text(const esp_mqtt_error_codes_t *eh, char *out, size_t cap)
{
    uint32_t f = eh->esp_tls_cert_verify_flags;
    if (f & MBEDTLS_X509_BADCERT_CN_MISMATCH) {
        snprintf(out, cap, "the broker's certificate is not for the name in the address (the host in mqtts://host must be in the certificate)");
    } else if (f & MBEDTLS_X509_BADCERT_NOT_TRUSTED) {
        snprintf(out, cap, "the broker's certificate is not signed by the trusted CA (check the CA certificate on this page)");
    } else if (f & (MBEDTLS_X509_BADCERT_EXPIRED | MBEDTLS_X509_BADCERT_FUTURE)) {
        snprintf(out, cap, "the broker's certificate is outside its dates (expired, or this device's clock is not set yet)");
    } else if (f) {
        char info[96];
        mbedtls_x509_crt_verify_info(info, sizeof(info), "", f);
        for (char *p = info; *p; p++) {
            if (*p == '\n') {
                *p = ' ';
            }
        }
        snprintf(out, cap, "the broker's certificate was refused: %s", info);
    } else if (abs(eh->esp_tls_stack_err) == 0x2700 || abs(eh->esp_tls_stack_err) == 0x3000) {
        // The certificate check failed but esp-tls did not say which part.
        // Try once more with only the name check off (a probe, never used
        // for data): if that works the name is wrong, else the signer.
        // The answer is kept: the client retries every few seconds.
        if (!cert_why[0]) {
            if (name_is_the_problem()) {
                snprintf(cert_why, sizeof(cert_why), "the broker's certificate is not for the name in the address (the host in mqtts://host must be in the certificate)");
            } else {
                snprintf(cert_why, sizeof(cert_why), "the broker's certificate is not trusted: not signed by the chosen CA, or expired, or this device's clock is wrong");
            }
        }
        snprintf(out, cap, "%s", cert_why);
    } else if (eh->esp_tls_last_esp_err != 0 || eh->esp_tls_stack_err != 0) {
        snprintf(out, cap, "cannot make a secure connection (TLS error 0x%x, mbedTLS -0x%x); is the port the broker's TLS port?",
                 (unsigned)eh->esp_tls_last_esp_err, (unsigned)abs(eh->esp_tls_stack_err));
    } else {
        out[0] = 0;
    }
}

static void setting(const char *key, char *out, size_t cap)
{
    nvs_handle_t h;
    size_t n = cap;
    out[0] = 0;
    if (nvs_open(UBWEB_NVS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_str(h, key, out, &n) != ESP_OK) {
            out[0] = 0;
        }
        nvs_close(h);
    }
}

// A short id for a peer name or device key: 8 hex digits of FNV-1a. Fixed
// length (topics stay short whatever the name), only [0-9a-f] (valid in
// object ids and JSON keys), and names that differ only in punctuation
// stay apart.
static void slug(const char *in, char *out, size_t cap)
{
    uint32_t h = 2166136261u;
    for (; *in; in++) {
        h = (h ^ (uint8_t)*in) * 16777619u;
    }
    snprintf(out, cap, "%08" PRIx32, h);
}

static void publish(const char *topic, const char *payload, int retain)
{
    if (client && connected) {
        esp_mqtt_client_publish(client, topic, payload, 0, 1, retain);
    }
}

// The device block and the common fields of every entity.
static cJSON *entity(const char *component, const char *obj, const char *name, char *topic, size_t tcap)
{
    snprintf(topic, tcap, "homeassistant/%s/%s/%s/config", component, node_id, obj);
    cJSON *e = cJSON_CreateObject();
    char uid[96];
    snprintf(uid, sizeof(uid), "%s_%s", node_id, obj);
    cJSON_AddStringToObject(e, "uniq_id", uid);
    cJSON_AddStringToObject(e, "name", name);
    cJSON_AddBoolToObject(e, "has_entity_name", 1);
    cJSON_AddStringToObject(e, "avty_t", t_avail);
    cJSON *d = cJSON_AddObjectToObject(e, "dev");
    cJSON *ids = cJSON_AddArrayToObject(d, "ids");
    cJSON_AddItemToArray(ids, cJSON_CreateString(node_id));
    cJSON_AddStringToObject(d, "name", cfg.node->name);
    cJSON_AddStringToObject(d, "mf", "usb-bridge");
#if CONFIG_IDF_TARGET_ESP32P4
    cJSON_AddStringToObject(d, "mdl", "ESP32-P4 sharing node");
#else
    cJSON_AddStringToObject(d, "mdl", "ESP32-S3 sharing node");
#endif
    cJSON_AddStringToObject(d, "sw", esp_app_get_description()->version);
    ubweb_wifi_t w = {0};
    cfg.net_status(&w);
    const char *ip = w.eth_up ? w.eth_ip : w.ip;
    if (ip[0]) {
        char url[48];
        snprintf(url, sizeof(url), "https://%s/", ip);
        cJSON_AddStringToObject(d, "cu", url);
    }
    return e;
}

static int dry;             // only list the entities, publish nothing
static int configs_changed; // set by a dry run

// Publishes e at topic (retained) and remembers the topic.
static void send_config(const char *topic, cJSON *e, char seen[][TOPIC_LEN], int *nseen)
{
    char *s = dry ? NULL : cJSON_PrintUnformatted(e);
    cJSON_Delete(e);
    if (s) {
        publish(topic, s, 1);
        free(s);
    }
    if (*nseen < MAX_OBJ) {
        snprintf(seen[(*nseen)++], TOPIC_LEN, "%s", topic);
    } else {
        ESP_LOGW(TAG, "MQTT: more than %d entities, %s left out of the cleanup list", MAX_OBJ, topic);
    }
}

static void state_entity(const char *component, const char *obj, const char *name, const char *tpl, const char *cat,
                         const char *dev_class, const char *unit, char seen[][TOPIC_LEN], int *nseen)
{
    char topic[TOPIC_LEN];
    cJSON *e = entity(component, obj, name, topic, sizeof(topic));
    cJSON_AddStringToObject(e, "stat_t", t_state);
    cJSON_AddStringToObject(e, "val_tpl", tpl);
    if (cat) {
        cJSON_AddStringToObject(e, "ent_cat", cat);
    }
    if (dev_class) {
        cJSON_AddStringToObject(e, "dev_cla", dev_class);
    }
    if (unit) {
        cJSON_AddStringToObject(e, "unit_of_meas", unit);
        cJSON_AddStringToObject(e, "stat_cla", "measurement");
    }
    if (strcmp(component, "binary_sensor") == 0) {
        cJSON_AddStringToObject(e, "pl_on", "ON");
        cJSON_AddStringToObject(e, "pl_off", "OFF");
    }
    send_config(topic, e, seen, nseen);
}

static void button(const char *obj, const char *name, const char *payload, const char *dev_class,
                   char seen[][TOPIC_LEN], int *nseen)
{
    char topic[TOPIC_LEN];
    cJSON *e = entity("button", obj, name, topic, sizeof(topic));
    cJSON_AddStringToObject(e, "cmd_t", t_cmd);
    cJSON_AddStringToObject(e, "pl_prs", payload);
    cJSON_AddStringToObject(e, "ent_cat", "config");
    if (dev_class) {
        cJSON_AddStringToObject(e, "dev_cla", dev_class);
    }
    send_config(topic, e, seen, nseen);
}

// A name for a device that stays the same while it is unplugged (the
// product name is remembered from when it was last seen) and tells two of
// the same kind apart: "Fake CDC serial FAKE0001", "CP2102 1a86:7523".
static struct {
    char key[128];
    char product[64];
} names[UB_MAX_KNOWN];

static void device_name(const char *key, const char *product, char *out, size_t cap)
{
    int slot = -1, free_slot = -1;
    for (int i = 0; i < UB_MAX_KNOWN; i++) {
        if (strcmp(names[i].key, key) == 0) {
            slot = i;
        } else if (!names[i].key[0] && free_slot < 0) {
            free_slot = i;
        }
    }
    if (product && product[0]) {
        if (slot < 0) {
            slot = free_slot >= 0 ? free_slot : 0;
        }
        snprintf(names[slot].key, sizeof(names[slot].key), "%s", key);
        snprintf(names[slot].product, sizeof(names[slot].product), "%s", product);
    }
    // The serial number (third part of the key) when short, else vid:pid.
    char id[40];
    const char *third = strchr(key, ':');
    third = third ? strchr(third + 1, ':') : NULL;
    if (third && strlen(third + 1) > 0 && strlen(third + 1) <= 16 && strcmp(third + 1, "?") != 0) {
        snprintf(id, sizeof(id), "%s", third + 1);
    } else {
        snprintf(id, sizeof(id), "%.9s", key);
    }
    if (slot >= 0 && names[slot].product[0]) {
        snprintf(out, cap, "%s %s", names[slot].product, id);
    } else {
        snprintf(out, cap, "USB %s", id);
    }
}

// Builds the state message; with configs, also (re)publishes discovery for
// the entities that exist now and removes those that went.
static char *build(int configs)
{
    static ub_node_status_t *stp; // a few KB: on the heap, only while MQTT is on
    if (stp == NULL && (stp = malloc(sizeof(*stp))) == NULL) {
        return NULL;
    }
#define st (*stp)
    ub_node_status(cfg.node, &st);
    ubweb_wifi_t w = {0};
    cfg.net_status(&w);
    cJSON *s = cJSON_CreateObject();
    cJSON_AddStringToObject(s, "version", esp_app_get_description()->version);
    cJSON_AddStringToObject(s, "network", w.eth_up ? "Ethernet" : w.sta_connected ? "Wi-Fi" : "none");
    cJSON_AddStringToObject(s, "ip", w.eth_up ? w.eth_ip : w.ip);
    if (w.sta_connected) {
        cJSON_AddNumberToObject(s, "rssi", w.rssi);
    }
    cJSON *peers = cJSON_AddObjectToObject(s, "peers");
    for (int i = 0; i < st.npeers; i++) {
        int up = !st.peers[i].p.reverse || st.peers[i].idle > 0;
        cJSON_AddStringToObject(peers, st.peers[i].p.name, up ? "ON" : "OFF");
    }
    cJSON *devs = cJSON_AddObjectToObject(s, "dev");
    ub_devinfo_t *list = ub_list_calloc(UB_BACKEND_MAX_DEVICES, sizeof(ub_devinfo_t));
    char(*gone)[128] = ub_list_calloc(UB_MAX_KNOWN, sizeof(char[128]));
    int c = 0, ng = 0;
    if (list && gone && cfg.node->backend) {
        c = cfg.node->backend->ops->list(cfg.node->backend, list, UB_BACKEND_MAX_DEVICES);
        c = c < 0 ? 0 : c;
        ng = ub_node_unplugged(cfg.node, list, c, gone, UB_MAX_KNOWN);
    }
    int nseen = 0;
    if (configs) {
        state_entity("sensor", "firmware", "Firmware", "{{ value_json.version }}", "diagnostic", NULL, NULL, seen, &nseen);
        state_entity("sensor", "network", "Network", "{{ value_json.network }}", "diagnostic", NULL, NULL, seen, &nseen);
        state_entity("sensor", "ip", "IP address", "{{ value_json.ip }}", "diagnostic", NULL, NULL, seen, &nseen);
        state_entity("sensor", "rssi", "Wi-Fi signal", "{{ value_json.rssi | default(none) }}", "diagnostic",
                     "signal_strength", "dBm", seen, &nseen);
        button("restart", "Restart", "restart", "restart", seen, &nseen);
        button("pair_code", "Show pairing code", "pair_code", NULL, seen, &nseen);
        for (int i = 0; i < st.npeers; i++) {
            char obj[80], name[96], tpl[160], sl[64];
            slug(st.peers[i].p.name, sl, sizeof(sl));
            snprintf(obj, sizeof(obj), "link_%s", sl);
            snprintf(name, sizeof(name), "Link to %s", st.peers[i].p.name);
            snprintf(tpl, sizeof(tpl), "{{ value_json.peers.get('%s', 'OFF') }}", st.peers[i].p.name);
            state_entity("binary_sensor", obj, name, tpl, NULL, "connectivity", NULL, seen, &nseen);
        }
    }
    for (int i = 0; i < c + ng; i++) {
        char key[128], sl[64], desc[160];
        if (i < c) {
            ub_device_key(&list[i], key, sizeof(key));
        } else {
            snprintf(key, sizeof(key), "%s", gone[i - c]);
        }
        device_name(key, i < c ? list[i].product : NULL, desc, sizeof(desc));
        slug(key, sl, sizeof(sl));
        const char *by = i < c ? ub_node_in_use(&st, list[i].dev.busid) : NULL;
        ub_line_t l;
        char mode[64] = "USB/IP";
        if (ub_node_get_serial(cfg.node, key, &l)) {
            char lt[24];
            ub_line_text(&l, lt, sizeof(lt));
            snprintf(mode, sizeof(mode), "serial port, %s", lt);
        }
        cJSON *d = cJSON_AddObjectToObject(devs, sl);
        cJSON_AddStringToObject(d, "present", i < c ? "ON" : "OFF");
        cJSON_AddStringToObject(d, "by", by ? by : "nobody");
        cJSON_AddStringToObject(d, "mode", mode);
        if (configs) {
            char obj[80], name[200], tpl[200];
            snprintf(obj, sizeof(obj), "present_%s", sl);
            snprintf(name, sizeof(name), "%.150s plugged in", desc);
            snprintf(tpl, sizeof(tpl), "{{ value_json.dev.get('%s', {}).get('present', 'OFF') }}", sl);
            state_entity("binary_sensor", obj, name, tpl, NULL, "plug", NULL, seen, &nseen);
            snprintf(obj, sizeof(obj), "by_%s", sl);
            snprintf(name, sizeof(name), "%.150s attached by", desc);
            snprintf(tpl, sizeof(tpl), "{{ value_json.dev.get('%s', {}).get('by', 'nobody') }}", sl);
            state_entity("sensor", obj, name, tpl, NULL, NULL, NULL, seen, &nseen);
            snprintf(obj, sizeof(obj), "mode_%s", sl);
            snprintf(name, sizeof(name), "%.150s mode", desc);
            snprintf(tpl, sizeof(tpl), "{{ value_json.dev.get('%s', {}).get('mode', '') }}", sl);
            state_entity("sensor", obj, name, tpl, "diagnostic", NULL, NULL, seen, &nseen);
        }
    }
    free(list);
    free(gone);
    if (configs && dry) {
        // Only checking: are these the entities already published?
        int same = nseen == npublished;
        for (int i = 0; same && i < nseen; i++) {
            same = strcmp(published[i], seen[i]) == 0;
        }
        configs_changed = !same;
    } else if (configs) {
        // Entities that went (a forgotten peer): an empty retained config removes them.
        for (int i = 0; i < npublished; i++) {
            int still = 0;
            for (int j = 0; j < nseen; j++) {
                still |= strcmp(published[i], seen[j]) == 0;
            }
            if (!still) {
                publish(published[i], "", 1);
            }
        }
        memcpy(published, seen, sizeof(seen[0]) * (size_t)nseen);
        npublished = nseen;
    }
    // Whole, however long: a cut JSON message would break every entity.
    char *txt = cJSON_PrintUnformatted(s);
    cJSON_Delete(s);
    return txt;
#undef st
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_mqtt_event_handle_t e = data;
    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED:
        last_why[0] = 0;
        connected = 1;
        fresh = 1;
        snprintf(status_text, sizeof(status_text), "connected to %s", s_uri);
        ESP_LOGI(TAG, "MQTT: connected to %s", s_uri);
        esp_mqtt_client_subscribe(e->client, t_cmd, 1);
        esp_mqtt_client_publish(e->client, t_avail, "online", 0, 1, 1);
        break;
    case MQTT_EVENT_DISCONNECTED:
        connected = 0;
        if (last_why[0]) { // the error before this disconnect said why
            snprintf(status_text, sizeof(status_text), "%s, retrying", last_why);
        } else {
            snprintf(status_text, sizeof(status_text), "not connected to %s, retrying", s_uri);
        }
        break;
    case MQTT_EVENT_ERROR:
        if (e->error_handle && e->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
            last_why[0] = 0;
            snprintf(status_text, sizeof(status_text), "the broker refused the connection (code %d: check user and password)",
                     e->error_handle->connect_return_code);
        } else {
            last_why[0] = 0;
            if (e->error_handle && strncmp(s_uri, "mqtts://", 8) == 0) {
                tls_error_text(e->error_handle, last_why, sizeof(last_why));
            }
            if (last_why[0]) {
                snprintf(status_text, sizeof(status_text), "%s, retrying", last_why);
                ESP_LOGW(TAG, "MQTT: %s", last_why);
            } else {
                snprintf(status_text, sizeof(status_text), "cannot reach %s, retrying", s_uri);
            }
        }
        break;
    case MQTT_EVENT_DATA:
        // A retained command would come back on every connect (a restart
        // loop): buttons are never retained, so such a message is ignored.
        if (e->retain) {
            ESP_LOGW(TAG, "MQTT: a retained message on the command topic is ignored");
        } else if (e->topic_len == (int)strlen(t_cmd) && strncmp(e->topic, t_cmd, (size_t)e->topic_len) == 0) {
            if (e->data_len == 7 && strncmp(e->data, "restart", 7) == 0) {
                ESP_LOGW(TAG, "MQTT: restart requested");
                cfg.restart();
            } else if (e->data_len == 9 && strncmp(e->data, "pair_code", 9) == 0) {
                ESP_LOGI(TAG, "MQTT: pairing code requested (shown on the page)");
                cfg.show_code();
            }
        }
        break;
    default:
        break;
    }
}

static void stop_client(void)
{
    if (client) {
        if (connected) {
            esp_mqtt_client_publish(client, t_avail, "offline", 0, 1, 1);
        }
        esp_mqtt_client_stop(client);
        esp_mqtt_client_destroy(client);
        client = NULL;
    }
    free(s_ca); // the client used it until now
    s_ca = NULL;
    connected = 0;
    npublished = 0;
    free(last_state);
    last_state = NULL;
}

static void start_client(void)
{
    char on[4];
    last_why[0] = 0;
    cert_why[0] = 0;
    setting("mqtt_on", on, sizeof(on));
    setting("mqtt_uri", s_uri, sizeof(s_uri));
    setting("mqtt_user", s_user, sizeof(s_user));
    setting("mqtt_pass", s_pass, sizeof(s_pass));
    if (strcmp(on, "1") != 0 || !s_uri[0]) {
        snprintf(status_text, sizeof(status_text), "off");
        return;
    }
    if (published == NULL) {
        published = calloc(MAX_OBJ, TOPIC_LEN);
        seen = calloc(MAX_OBJ, TOPIC_LEN);
    }
    if (published == NULL || seen == NULL) {
        snprintf(status_text, sizeof(status_text), "out of memory");
        return;
    }
    esp_mqtt_client_config_t mc = {0};
    mc.broker.address.uri = s_uri;
    int tls = strncmp(s_uri, "mqtts://", 8) == 0;
    if (tls) {
        // The broker's certificate is always verified, name included (the
        // host in the address must be in the certificate). Trust comes from
        // the pasted CA, or from the public CAs built into the firmware.
        char trust[8];
        setting("mqtt_trust", trust, sizeof(trust));
        if (strcmp(trust, "ca") == 0) {
            s_ca = load_ca();
            if (s_ca == NULL) {
                snprintf(status_text, sizeof(status_text), "no CA certificate stored: paste the broker's CA on the page");
                return;
            }
            mc.broker.verification.certificate = s_ca;
            mc.broker.verification.certificate_len = strlen(s_ca) + 1; // PEM: the NUL counts
        } else {
            mc.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
        }
    }
    mc.credentials.username = s_user[0] ? s_user : NULL;
    mc.credentials.authentication.password = s_pass[0] ? s_pass : NULL;
    mc.credentials.client_id = node_id;
    mc.session.last_will.topic = t_avail;
    mc.session.last_will.msg = "offline";
    mc.session.last_will.qos = 1;
    mc.session.last_will.retain = 1;
    mc.session.keepalive = 60;
    mc.network.timeout_ms = tls ? 8000 : 3000; // a reload waits at most this long for the client to stop
    mc.buffer.size = 4096;
    mc.task.stack_size = tls ? 10240 : 6144;
    client = esp_mqtt_client_init(&mc);
    if (client == NULL) {
        snprintf(status_text, sizeof(status_text), "the address %s is not usable", s_uri);
        free(s_ca);
        s_ca = NULL;
        return;
    }
    esp_mqtt_client_register_event(client, ESP_EVENT_ANY_ID, on_event, NULL);
    if (esp_mqtt_client_start(client) != ESP_OK) {
        snprintf(status_text, sizeof(status_text), "MQTT did not start");
        esp_mqtt_client_destroy(client);
        client = NULL;
        free(s_ca);
        s_ca = NULL;
        return;
    }
    snprintf(status_text, sizeof(status_text), "connecting to %s", s_uri);
    ESP_LOGI(TAG, "MQTT: Home Assistant entities on, broker %s", s_uri);
}

void ha_mqtt_start(const ha_cfg_t *c)
{
    cfg = *c;
    uint8_t mac[6];
    esp_base_mac_addr_get(mac); // the Wi-Fi station MAC on the S3
    snprintf(node_id, sizeof(node_id), "usbbridge_%02x%02x%02x", mac[3], mac[4], mac[5]);
    snprintf(t_state, sizeof(t_state), "usb-bridge/%s/state", node_id);
    snprintf(t_avail, sizeof(t_avail), "usb-bridge/%s/status", node_id);
    snprintf(t_cmd, sizeof(t_cmd), "usb-bridge/%s/cmd", node_id);
    start_client();
}

void ha_mqtt_reload(void) { reload = 1; }

void ha_mqtt_tick(void)
{
    if (reload) {
        reload = 0;
        stop_client();
        start_client();
    }
    if (!client || !connected) {
        return;
    }
    static int64_t last_check;
    // Discovery on connect, and when the set of peers or devices changed
    // (checked every 10 s without publishing). The flag is taken and
    // cleared at once, so a connect during the check is not lost.
    int configs = __atomic_exchange_n(&fresh, 0, __ATOMIC_SEQ_CST);
    if (configs) {
        free(last_state); // the state goes out again too (a broker may forget retained messages)
        last_state = NULL;
    } else if (now_s() - last_check >= 10) {
        last_check = now_s();
        dry = 1;
        free(build(1));
        dry = 0;
        configs = configs_changed;
    }
    char *txt = build(configs);
    if (txt == NULL) {
        return; // out of memory: next time
    }
    if (last_state == NULL || strcmp(txt, last_state) != 0 || now_s() - last_state_at >= 60) {
        publish(t_state, txt, 1);
        free(last_state);
        last_state = txt;
        last_state_at = now_s();
    } else {
        free(txt);
    }
}

void ha_mqtt_status(char *out, size_t cap) { snprintf(out, cap, "%s", status_text); }
