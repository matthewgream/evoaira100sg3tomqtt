// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

/**
 * EvoAir A100S G3 to MQTT: read the ventilation unit's live values (Acetec EvoAir A100S G3, Modbus TCP) every interval - its operating
 * mode, the supply, exhaust and outdoor air temperatures, the supply and exhaust fan capacities, and whether its ECO and winter functions
 * are enabled (settings) - and publish them as one JSON object, to <mqtt-topic>/state.
 *
 * And every evocloud-interval, its alarms: the unit reports them to Acetec's cloud (evocloud), and no Modbus register for them is known,
 * so log in there, read the equipment's alarm list, log out, and publish the list (retained), to <mqtt-topic>/alarms. And, in the same
 * login, its timers (the week's: a day or days, a time, a mode - only the cloud has them), to <mqtt-topic>/timers. Read-only there:
 * nothing is acknowledged or set in the cloud
 *
 * And requests (the house's huustool protocol): <mqtt-topic>/request -> <mqtt-topic>/response - ping, describe, refresh, the unit's
 * registers read and written directly (modbus-read, modbus-write), and a cloud check now (cloud-check); served between the readings, on
 * the one connection to the unit. <mqtt-topic>/status: online, offline (its will). requests=read refuses the writes, none takes none
 */

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include <curl/curl.h>
#include <modbus.h>

#define MQTT_CONNECT_TIMEOUT 60
#define MQTT_PUBLISH_QOS     0
#define MQTT_PUBLISH_RETAIN  false
#include "include/mqtt_linux.h"
#include "include/request_linux.h"

#include "include/config_linux.h"

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

#define CONFIG_FILE_DEFAULT        "evoaira100sg3tomqtt.cfg"

#define EVOAIR_HOST_DEFAULT        "evoair.local"
#define EVOAIR_PORT_DEFAULT        502
#define EVOAIR_UNIT_DEFAULT        1
#define EVOAIR_TIMEOUT_DEFAULT     5000 // ms, a connect or a read: the unit takes up to ~4 s at times (1500 until 2026-12-02: ~30 % of the minutes failed)
#define INTERVAL_DEFAULT           60

#define MQTT_SERVER_DEFAULT        "mqtt://localhost"
#define MQTT_CLIENT_DEFAULT        "evoaira100sg3tomqtt"
#define MQTT_TOPIC_DEFAULT         "evoair"

#define FAILURES_MAXIMUM           3   // reads failing in a row: the connection's gone, nothing published this time
#define REQUEST_REGISTERS_MAXIMUM  256 // a modbus-read at once (one by one: ~50 ms each, the unit's timeout each that fails)
#define REQUEST_POLL_MS            100 // how often waiting requests are looked for, between the readings

#define EVOCLOUD_URL_DEFAULT       "https://evocloud.acetec.se/evocloud"
#define EVOCLOUD_EQUIPMENT_DEFAULT 288
#define EVOCLOUD_INTERVAL_DEFAULT  10800 // every 3 h
#define CLOCK_INTERVAL_DEFAULT     86400 // the unit's clock set this often (and at the start); 0: not
#define CLOCK_REGISTER             5121  // System_settings.SetTime.Epoch: set only (reads 0), 32 bits, low word first (5121, 5122)
#define EVOCLOUD_INTERVAL_MINIMUM  600   // a login each check: not more often than every 10 min
#define EVOCLOUD_TIMEOUT           20    // seconds, a request (10 to connect)
#define EVOCLOUD_PAGE_MAXIMUM      (1024 * 1024)
#define EVOCLOUD_CA_PATH           "/etc/ssl/certs"
#define EVOCLOUD_QOS               1
#define EVOCLOUD_RETAIN            true // a state: the broker hands it to each new subscriber (the watchdog, after a restart)

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

// the unit's live values: its "Measure.*" properties, where the property id is the 0-based holding register (FC 03); and two of its
// settings, its ECO and winter functions enabled or not (configuration, as profiles that drive what the unit does - not what it is doing
// now: mode_extra says that, e.g. "Winter Mode"). Read one at a time: the unit fails a block read that spans an address it doesn't
// implement. Labels as the unit's own (English) web interface shows them.

static const char *const MODE_NAMES[] = { "Standby",          "Stop",       "Economy",    "Comfort",   "Forced",        "Overpressure Time", "Forced Time",  "External Fire",    "External Stop",    "External Economy",   "External Comfort",
                                          "External Forced",  "External 1", "External 2", "Timer Off", "Timer Economy", "Timer Comfort",     "Timer Forced", "Timer External 1", "Timer External 2", "Timer Economy AirQ", "Timer Comfort AirQ",
                                          "Timer Forced AirQ" };
static const char *const MODE_EXTRA_NAMES[] = { "Off", "Defrost", "Keep Warm", "Freeze Protection", "Cool Recovery", "Free Cooling", "ReserveRun", "Moisture reduction", "Winter Mode", "De-icing", "VVX Check", "Startup", "Presence" };

typedef enum { VALUE_ENUM, VALUE_BOOLEAN, VALUE_TENTHS, VALUE_INTEGER } value_type_t;

typedef struct {
    const char *name; // its JSON member
    int address;
    value_type_t type;
    const char *const *labels; // VALUE_ENUM: by value
    int labels_count;
} evoair_register_t;

#define LABELS(a) a, (int)(sizeof(a) / sizeof((a)[0]))

static const evoair_register_t evoair_registers[] = {
    { "mode", 1100, VALUE_ENUM, LABELS(MODE_NAMES) },             // Measure.op_mode.current - Driftläge
    { "mode_extra", 1101, VALUE_ENUM, LABELS(MODE_EXTRA_NAMES) }, // Measure.op_mode.second - Driftläge Extra
    { "temperature_supply", 1110, VALUE_TENTHS, NULL, 0 },        // Measure.temp.tl - Tilluft, °C, signed x10
    { "temperature_exhaust", 1111, VALUE_TENTHS, NULL, 0 },       // Measure.temp.fl - Frånluft, °C, signed x10
    { "temperature_outdoor", 1112, VALUE_TENTHS, NULL, 0 },       // Measure.temp.ul - Uteluft, °C, signed x10
    { "capacity_supply", 1150, VALUE_INTEGER, NULL, 0 },          // Measure.fan.tl_perc - Tilluft fläktstyrsignal, %
    { "capacity_exhaust", 1160, VALUE_INTEGER, NULL, 0 },         // Measure.fan.fl_perc - Frånluft fläktstyrsignal, %
    { "eco_mode_enabled", 400, VALUE_BOOLEAN, NULL, 0 },          // Functions.ECO.Mode - ECO Mode (a setting): 0 Off, 1 On
    { "winter_mode_enabled", 455, VALUE_BOOLEAN, NULL, 0 },       // Functions.WinterOperation.Mode - Winter Mode (a setting): 0 Off, 1 On
    { "cooling_boost_enabled", 430, VALUE_BOOLEAN, NULL, 0 },     // Functions.Cooling.Boost - Cooling Boost (a setting): 0 Off, 1 On
    { "cooling_recovery_enabled", 435, VALUE_BOOLEAN, NULL, 0 },  // Functions.Cooling.Recovery - Cooling Recovery (a setting)
    { "free_cooling_enabled", 440, VALUE_BOOLEAN, NULL, 0 },      // Functions.FreeCooling.OutdoorAir - Free Cooling (a setting)
    { "defrosting_enabled", 450, VALUE_BOOLEAN, NULL, 0 },        // Functions.Defrosting.Mode - Defrosting (a setting)
    { "timer_enabled", 1016, VALUE_BOOLEAN, NULL, 0 },            // Various.Mode.Timer - Timer: 0 Off, 1 On (on: the mode is its timers', "Timer Economy", …)
};
#define EVOAIR_REGISTERS_COUNT (int)(sizeof(evoair_registers) / sizeof(evoair_registers[0]))

// the unit's alarms, numbered and named as its alarm settings have them (Alarm_settings.*, "Id N" in modbus/registers.csv); the cloud's
// alarm list names them the same way ("Fan Exhaust Air"). Each is published, listed or not, so that each one clears on its own
typedef struct {
    int id;
    const char *name;
} evocloud_kind_t;

static const evocloud_kind_t evocloud_kinds[] = {
    { 1, "Communication Disp." },
    { 2, "Alarm TCP/IP" },
    { 3, "Internet" },
    { 4, "Cloud" },
    { 5, "Fan Supply Air" },
    { 6, "Fan Exhaust Air" },
    { 7, "Heat Exchanger" },
    { 8, "Low Water Temp" },
    { 9, "Low Supply Air Temp" },
    { 10, "Low Exhaust Air Temp" },
    { 11, "TempSens Supply Air" },
    { 12, "TempSens Exhaust Air" },
    { 13, "TempSens Outdoor Air" },
    { 14, "TempSens Water" },
    { 15, "Humidity Sensor" },
    { 16, "Pressure Supply Air" },
    { 17, "Pressure Exhaust Air" },
    { 18, "Alarm Fire" },
    { 19, "High Afterheat Temp" },
    { 23, "Communication Stepp." },
};
#define EVOCLOUD_KINDS_COUNT (int)(sizeof(evocloud_kinds) / sizeof(evocloud_kinds[0]))

// evocloud.acetec.se sends its certificate without the intermediate that issued it (a browser fetches that itself, from the certificate's
// CA Issuers URL), so it's here: Certum DV TLS G2 R39 CA, issued by Certum Trusted Root CA, valid to 2039-06-05, SHA-256
// 83:C0:A5:A7:68:44:C8:40:DF:AF:82:0F:FD:02:AD:F6:57:3A:26:82:3E:F6:AF:75:8A:33:84:A0:AC:04:40:83 - trusted along with the system's roots
static char evocloud_ca[] = "-----BEGIN CERTIFICATE-----\n"
                            "MIIGnTCCBIWgAwIBAgIRAKgt2eXcr98TIF5wBD5rlagwDQYJKoZIhvcNAQENBQAw\n"
                            "ejELMAkGA1UEBhMCUEwxITAfBgNVBAoTGEFzc2VjbyBEYXRhIFN5c3RlbXMgUy5B\n"
                            "LjEnMCUGA1UECxMeQ2VydHVtIENlcnRpZmljYXRpb24gQXV0aG9yaXR5MR8wHQYD\n"
                            "VQQDExZDZXJ0dW0gVHJ1c3RlZCBSb290IENBMB4XDTI0MDYxODA3NDEyMloXDTM5\n"
                            "MDYwNTA3NDEyMlowUjELMAkGA1UEBhMCUEwxITAfBgNVBAoMGEFzc2VjbyBEYXRh\n"
                            "IFN5c3RlbXMgUy5BLjEgMB4GA1UEAwwXQ2VydHVtIERWIFRMUyBHMiBSMzkgQ0Ew\n"
                            "ggIiMA0GCSqGSIb3DQEBAQUAA4ICDwAwggIKAoICAQCo52NXEXWoO2w6zQeBtNer\n"
                            "d5ahhe8RgM8XVpwGEFoovjHc4K+Cp3auUWVlt7/ARthJoxOttF+jaSrlSve9mWnm\n"
                            "TJOo1QLuoOTWuZ9XUkMjDG1ztTbFsgRqQyOtZsDqniHD79wqD49DQW4geVslp9/L\n"
                            "iTQKUpPawtAwpBeoaRXL8RJ8xjNA+2bEr6vesz2MEvvhpWBSWNAIR5O5YbiLztQ9\n"
                            "KdOuBYS0CW59ptuCjg3AuLcp8aOjk9z/kJc8xKkO48hLTp+HpdHkuI+iFWZn0aCL\n"
                            "lM/ngpdoBw+NGs6TMC8B6BcK7y/zl8FsNC4gE86Kfd8J9zWhCA7umHnBXCSYCKRx\n"
                            "H5o7DtoGiWXvcRKYpGtWt9czdUa1edSk5mTrwZGEXLAkX1ECiAq4GS5vEGjrEQ1u\n"
                            "x8mag2LDh7ZnXdcyzkKZKGsx7uExe3Nx5gWWZMXFrZ5v+uxynKogHUY2vdIMB3dn\n"
                            "9qRYwpzvn3msfBbkRTAcS9eis1AY0Xxqlt3aXkVyqfKhdJxOPpzATM+Ve4jZSd1n\n"
                            "LzEj+kFuHnv2jyOY3Vb35n3EmW8yAwG1OWX/QnemMA5s2fZ+ZydHOTG4DkwXnaTr\n"
                            "R/vUhM+FNywNUlvzYjcM6zt3Ysf9M1hK5PjUEKzsPf5BrIp0fs1zhlVC+cgBN2+J\n"
                            "PtYwxP1nNpxwBgtIPoTk6wIDAQABo4IBRDCCAUAwcQYIKwYBBQUHAQEEZTBjMDcG\n"
                            "CCsGAQUFBzAChitodHRwOi8vc3ViY2EucmVwb3NpdG9yeS5jZXJ0dW0ucGwvY3Ry\n"
                            "Y2EuY2VyMCgGCCsGAQUFBzABhhxodHRwOi8vc3ViY2Eub2NzcC1jZXJ0dW0uY29t\n"
                            "MB8GA1UdIwQYMBaAFIz7HHW8AtOfTi5I2flgVKrEs0/6MBIGA1UdEwEB/wQIMAYB\n"
                            "Af8CAQAwNQYDVR0fBC4wLDAqoCigJoYkaHR0cDovL3N1YmNhLmNybC5jZXJ0dW0u\n"
                            "cGwvY3RyY2EuY3JsMB0GA1UdJQQWMBQGCCsGAQUFBwMCBggrBgEFBQcDATAOBgNV\n"
                            "HQ8BAf8EBAMCAQYwEQYDVR0gBAowCDAGBgRVHSAAMB0GA1UdDgQWBBQzqHe3AThv\n"
                            "Xx8kJKIebBTjbiID3zANBgkqhkiG9w0BAQ0FAAOCAgEACDQ1ggBelZZ/NYs1nFKW\n"
                            "HnDrA8Y4pv0lvxLzSAC4ejGavMXqPTXHA+DEh9kHNd8tVlo24+6YN96Gspb1kMXR\n"
                            "uuql23/6R6Fpqg49dkQ1/DobsWvAHoYeZvsaAgaKRD3bvsAcB0JBhyBVT/88S9gu\n"
                            "DnS5YKMldiLMkVW1Noskd4dHEJ2mkJcVzJIJ0Y4johA1lC1JnZMjkB8ZTNIblkgJ\n"
                            "K6PqlhYkeMOkx+XbmUuUgh29T0sPne7/V6PHnbEJIxUs40+iLCF0HrdqZypjvWQq\n"
                            "pSmHRHI3UWVERDeERca0uJ3I+a5ER9vUL9u5ilGG4afyx7QwzitBG+1rU3nRsHyZ\n"
                            "g6osILL/MWc0AbWJMyKzQ9Guj+uwq47h6BC9BsWF34pJeDC8EuN3HNxPlSWSII9l\n"
                            "Omwtipvq0EL1iocJhXdlsG+jIUVs/Sl/Um9JiZV+h/MoytnrPrWMIj+0zz6BdaPP\n"
                            "2sT6wcLzpnwYcE9FWSbQrzNpL283EOUkObjc8AIxICzPHGusF0IqsO+sj9XzvLTh\n"
                            "TjKfFlzx4NR8gbK7m8sXq6cgP4UAtyvDswebFIRQiuhjqOT9G7+56+4zC0RaEZx/\n"
                            "LwoFE+ObVXxX674szQvIc+7WPCooVsUbwZIikzJqZb4gJQ1OQx23CgyyYlsPHIDN\n"
                            "8FpPkganuCwy++7umTkM7+Q=\n"
                            "-----END CERTIFICATE-----\n";

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

const struct option config_options[] = {
    { "config", required_argument, 0, 0 },             // config
    { "mqtt-server", required_argument, 0, 0 },        // mqtt
    { "mqtt-client", required_argument, 0, 0 },        // mqtt
    { "mqtt-topic", required_argument, 0, 0 },         // mqtt
    { "mqtt-username", required_argument, 0, 0 },      // mqtt (optional)
    { "mqtt-password", required_argument, 0, 0 },      // mqtt (optional; in the startup line only as set)
    { "requests", required_argument, 0, 0 },           // requests: all, read, none
    { "evoair-host", required_argument, 0, 0 },        // evoair
    { "evoair-port", required_argument, 0, 0 },        // evoair
    { "evoair-unit", required_argument, 0, 0 },        // evoair
    { "evoair-timeout", required_argument, 0, 0 },     // evoair
    { "interval", required_argument, 0, 0 },           // interval
    { "evocloud-url", required_argument, 0, 0 },       // evocloud
    { "evocloud-equipment", required_argument, 0, 0 }, // evocloud
    { "evocloud-email", required_argument, 0, 0 },     // evocloud
    { "evocloud-password", required_argument, 0, 0 },  // evocloud (in the startup line only as set)
    { "evocloud-interval", required_argument, 0, 0 },  // evocloud
    { "evocloud-topic", required_argument, 0, 0 },     // evocloud
    { "evocloud-timers-topic", required_argument, 0, 0 }, // evocloud
    { "clock-interval", required_argument, 0, 0 },     // clock
    { "clock-zone", required_argument, 0, 0 },         // clock
    { "debug", required_argument, 0, 0 },              // debug
    { 0, 0, 0, 0 },
};

bool debug = false;
MqttConfig mqtt_config;
const char *mqtt_topic; // the base: <mqtt-topic>/state, <mqtt-topic>/alarms, <mqtt-topic>/status, <mqtt-topic>/request
char mqtt_topic_state[128];
char mqtt_topic_status[128];
request_policy_t requests = REQUESTS_ALL;
const char *evoair_host;
int evoair_port;
int evoair_unit;
int evoair_timeout;
int interval;
char evocloud_url[256];
int evocloud_equipment;
const char *evocloud_email;
const char *evocloud_password;
int evocloud_interval;
char evocloud_topic_default[128];
const char *evocloud_topic;
char evocloud_timers_topic_default[128];
const char *evocloud_timers_topic;
bool evocloud_enabled = false;
int clock_interval;
const char *clock_zone;

bool config(const int argc, const char *argv[]) {
    if (!config_load(CONFIG_FILE_DEFAULT, argc, argv, config_options))
        return false;
    debug = config_get_bool("debug", false);
    mqtt_config.server = config_get_string("mqtt-server", MQTT_SERVER_DEFAULT);
    mqtt_config.client = config_get_string("mqtt-client", MQTT_CLIENT_DEFAULT);
    mqtt_config.debug = debug;
    mqtt_config.username = config_get_string("mqtt-username", "");
    mqtt_config.password = config_get_string("mqtt-password", "");
    mqtt_topic = config_get_string("mqtt-topic", MQTT_TOPIC_DEFAULT);
    snprintf(mqtt_topic_state, sizeof(mqtt_topic_state), "%s/state", mqtt_topic);
    snprintf(mqtt_topic_status, sizeof(mqtt_topic_status), "%s/status", mqtt_topic);
    mqtt_config.status_topic = mqtt_topic_status;
    const char *policy = config_get_string("requests", "all");
    if (!request_policy_parse(policy, &requests)) {
        fprintf(stderr, "config: requests: all, read or none (not '%s')\n", policy);
        return false;
    }
    evoair_host = config_get_string("evoair-host", EVOAIR_HOST_DEFAULT);
    evoair_port = config_get_integer("evoair-port", EVOAIR_PORT_DEFAULT);
    evoair_unit = config_get_integer("evoair-unit", EVOAIR_UNIT_DEFAULT);
    evoair_timeout = config_get_integer("evoair-timeout", EVOAIR_TIMEOUT_DEFAULT);
    if (evoair_timeout < 100)
        evoair_timeout = 100;
    interval = config_get_integer("interval", INTERVAL_DEFAULT);
    if (interval < 1)
        interval = 1;
    snprintf(evocloud_url, sizeof(evocloud_url), "%s", config_get_string("evocloud-url", EVOCLOUD_URL_DEFAULT));
    for (size_t length = strlen(evocloud_url); length > 0 && evocloud_url[length - 1] == '/'; length--)
        evocloud_url[length - 1] = '\0';
    evocloud_equipment = config_get_integer("evocloud-equipment", EVOCLOUD_EQUIPMENT_DEFAULT);
    evocloud_email = config_get_string("evocloud-email", "");
    evocloud_password = config_get_string("evocloud-password", "");
    evocloud_interval = config_get_integer("evocloud-interval", EVOCLOUD_INTERVAL_DEFAULT);
    if (evocloud_interval > 0 && evocloud_interval < EVOCLOUD_INTERVAL_MINIMUM)
        evocloud_interval = EVOCLOUD_INTERVAL_MINIMUM;
    snprintf(evocloud_topic_default, sizeof(evocloud_topic_default), "%s/alarms", mqtt_topic);
    evocloud_topic = config_get_string("evocloud-topic", evocloud_topic_default);
    snprintf(evocloud_timers_topic_default, sizeof(evocloud_timers_topic_default), "%s/timers", mqtt_topic);
    evocloud_timers_topic = config_get_string("evocloud-timers-topic", evocloud_timers_topic_default);
    evocloud_enabled = *evocloud_email != '\0' && *evocloud_password != '\0' && evocloud_interval > 0;
    clock_interval = config_get_integer("clock-interval", CLOCK_INTERVAL_DEFAULT);
    clock_zone = config_get_string("clock-zone", "");
    if (*clock_zone != '\0') { // the house's, if not the host's
        setenv("TZ", clock_zone, 1);
        tzset();
    }
    return true;
}

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

char evoair_error[128] = "";

// a connection for each read of the values: by name (getaddrinfo, so evoair.local works), closed again after
modbus_t *evoair_open(void) {
    char port[8];
    snprintf(port, sizeof(port), "%d", evoair_port);
    modbus_t *ctx = modbus_new_tcp_pi(evoair_host, port);
    if (ctx == NULL) {
        snprintf(evoair_error, sizeof(evoair_error), "%s", modbus_strerror(errno));
        return NULL;
    }
    modbus_set_slave(ctx, evoair_unit);
    modbus_set_response_timeout(ctx, (uint32_t)(evoair_timeout / 1000), (uint32_t)((evoair_timeout % 1000) * 1000)); // the connect's too
    if (modbus_connect(ctx) == -1) {
        snprintf(evoair_error, sizeof(evoair_error), "%s", modbus_strerror(errno));
        modbus_free(ctx);
        return NULL;
    }
    return ctx;
}

void evoair_close(modbus_t *ctx) {
    modbus_close(ctx);
    modbus_free(ctx);
}

// the connection afresh, after a read that failed: its answer, arriving late on the old one, would be taken for the next read's (the
// unit's "Invalid data"). NULL (and evoair_error) if it can't be had
modbus_t *evoair_reopen(modbus_t *ctx) {
    evoair_close(ctx);
    return evoair_open();
}

// a value as JSON: a label for an enum (its number if the unit reports one it doesn't list), true or false for a boolean (its number if
// neither 0 nor 1), a number otherwise
void evoair_format(const evoair_register_t *reg, const uint16_t raw, char *text, const size_t size) {
    const int value = (int16_t)raw;
    switch (reg->type) {
    case VALUE_ENUM:
        if (value >= 0 && value < reg->labels_count)
            snprintf(text, size, "\"%s\"", reg->labels[value]);
        else
            snprintf(text, size, "%d", value);
        break;
    case VALUE_BOOLEAN:
        if (value == 0 || value == 1)
            snprintf(text, size, "%s", value == 1 ? "true" : "false");
        else
            snprintf(text, size, "%d", value);
        break;
    case VALUE_TENTHS:
        snprintf(text, size, "%.1f", (double)value / 10.0);
        break;
    case VALUE_INTEGER:
    default:
        snprintf(text, size, "%d", value);
        break;
    }
}

char evoair_message[1024];
time_t evoair_read_last = 0, evoair_failing_since = 0; // the last reading that worked; since when they've failed (0: they don't)

// read the values and publish; false if the unit can't be reached or the connection goes (a single failed read: that member null)
bool evoair_publish(const time_t ts) {
    modbus_t *ctx = evoair_open();
    if (ctx == NULL)
        return false;
    int length = snprintf(evoair_message, sizeof(evoair_message), "{\"ts\":%lld", (long long)ts);
    int failures = 0;
    for (int i = 0; i < EVOAIR_REGISTERS_COUNT && failures < FAILURES_MAXIMUM; i++) {
        const evoair_register_t *reg = &evoair_registers[i];
        uint16_t raw;
        char text[64] = "null";
        int rc = modbus_read_registers(ctx, reg->address, 1, &raw);
        if (rc != 1) { // once more, on a fresh connection
            snprintf(evoair_error, sizeof(evoair_error), "register %d: %s", reg->address, modbus_strerror(errno));
            if (debug)
                fprintf(stderr, "evoair: %s, again on a fresh connection\n", evoair_error);
            if ((ctx = evoair_reopen(ctx)) == NULL)
                return false;
            rc = modbus_read_registers(ctx, reg->address, 1, &raw);
        }
        if (rc == 1) {
            evoair_format(reg, raw, text, sizeof(text));
            failures = 0;
        } else {
            snprintf(evoair_error, sizeof(evoair_error), "register %d: %s", reg->address, modbus_strerror(errno));
            if (debug)
                fprintf(stderr, "evoair: %s\n", evoair_error);
            failures++;
        }
        if (length > 0 && (size_t)length < sizeof(evoair_message))
            length += snprintf(evoair_message + length, sizeof(evoair_message) - (size_t)length, ",\"%s\":%s", reg->name, text);
    }
    evoair_close(ctx);
    if (failures >= FAILURES_MAXIMUM)
        return false;
    if (length > 0 && (size_t)length < sizeof(evoair_message))
        length += snprintf(evoair_message + length, sizeof(evoair_message) - (size_t)length, "}");
    if (length <= 0 || (size_t)length >= sizeof(evoair_message))
        return false;
    mqtt_send_with(mqtt_topic_state, evoair_message, length, MQTT_PUBLISH_QOS, true); // retained: a state, there at once for a newcomer
    if (debug)
        printf("published '%s': %s\n", mqtt_topic_state, evoair_message);
    evoair_read_last = ts;
    return true;
}

// -----------------------------------------------------------------------------------------------------------------------------------------
// the cloud's alarms (evocloud): log in (a Django form: its csrfmiddlewaretoken, email, password), read the equipment's Alarms page, log out.
// Only these pages: never one of the page's links (its "acknowledge"), never the cloud's control API (which sets the unit's fields)
// -----------------------------------------------------------------------------------------------------------------------------------------

#define EVOCLOUD_LISTED_MAXIMUM 32 // alarms listed at once
#define EVOCLOUD_OTHERS_MAXIMUM 16 // names not among the kinds: remembered (until a restart), so that each of them clears too
#define EVOCLOUD_FIELD_MAXIMUM  96
#define EVOCLOUD_TIMERS_MAXIMUM 32 // timers listed

typedef struct {
    char level[EVOCLOUD_FIELD_MAXIMUM]; // B-Larm, ...
    char name[EVOCLOUD_FIELD_MAXIMUM];
    char time[EVOCLOUD_FIELD_MAXIMUM];         // as the cloud shows it (YYYY-MM-DD HH:MM:SS)
    char acknowledged[EVOCLOUD_FIELD_MAXIMUM]; // when, as the cloud shows it; empty: not acknowledged
} evocloud_alarm_t;

evocloud_alarm_t evocloud_listed[EVOCLOUD_LISTED_MAXIMUM];
int evocloud_listed_count = 0;

// a timer: at its time, on its day(s), the unit goes to its mode (while its timers are on: Various.Mode.Timer, 1016) - each as the cloud
// shows it ("Saturday", "14:35", "Forced", "Active")
typedef struct {
    int number;
    char days[EVOCLOUD_FIELD_MAXIMUM];
    char time[EVOCLOUD_FIELD_MAXIMUM];
    char mode[EVOCLOUD_FIELD_MAXIMUM];
    char state[EVOCLOUD_FIELD_MAXIMUM]; // "Active", or not
} evocloud_timer_t;

evocloud_timer_t evocloud_timers[EVOCLOUD_TIMERS_MAXIMUM];
int evocloud_timers_count = 0;
bool evocloud_timers_ok = false; // the last check read them
char evocloud_timers_error[256] = "";
char evocloud_others[EVOCLOUD_OTHERS_MAXIMUM][EVOCLOUD_FIELD_MAXIMUM];
int evocloud_others_count = 0;
char evocloud_error[256] = "";
volatile bool *evocloud_running = NULL; // execute()'s: a stop ends a check at once, not after its requests' timeouts

typedef struct {
    char *data; // always terminated
    size_t length;
} evocloud_page_t;

size_t evocloud_write(char *data, size_t size, size_t count, void *context) {
    evocloud_page_t *page = (evocloud_page_t *)context;
    const size_t bytes = size * count;
    if (page->length + bytes > EVOCLOUD_PAGE_MAXIMUM)
        return 0; // a page this big isn't the one: fail the request
    char *grown = realloc(page->data, page->length + bytes + 1);
    if (grown == NULL)
        return 0;
    memcpy(grown + page->length, data, bytes);
    page->data = grown;
    page->length += bytes;
    page->data[page->length] = '\0';
    return bytes;
}

int evocloud_progress(void *context __attribute__((unused)), curl_off_t download_total __attribute__((unused)), curl_off_t download_now __attribute__((unused)), curl_off_t upload_total __attribute__((unused)),
                      curl_off_t upload_now __attribute__((unused))) {
    return evocloud_running != NULL && !*evocloud_running ? 1 : 0;
}

// a request: a GET, or a POST of form; its page and its HTTP status. false, with evocloud_error, if it can't be made
bool evocloud_request(CURL *curl, const char *what, const char *url, const char *form, const char *referer, evocloud_page_t *page, long *status) {
    page->length = 0;
    page->data[0] = '\0';
    curl_easy_setopt(curl, CURLOPT_URL, url);
    if (form != NULL)
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, form);
    else
        curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_REFERER, referer);
    const CURLcode result = curl_easy_perform(curl);
    if (result != CURLE_OK) {
        snprintf(evocloud_error, sizeof(evocloud_error), "%s: %s", what, curl_easy_strerror(result));
        return false;
    }
    *status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, status);
    return true;
}

// the text of some HTML: its tags dropped, the usual entities decoded, its whitespace collapsed and trimmed
void html_text(const char *start, const char *end, char *text, const size_t size) {
    static const struct {
        const char *entity;
        char character;
    } entities[] = { { "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' }, { "&quot;", '"' }, { "&#39;", '\'' }, { "&#x27;", '\'' }, { "&nbsp;", ' ' } };
    size_t length = 0;
    bool space = false, tag = false;
    for (const char *p = start; p < end && *p != '\0'; p++) {
        char c = *p;
        if (tag) {
            if (c == '>')
                tag = false;
            continue;
        }
        if (c == '<') {
            tag = true;
            continue;
        }
        if (c == '&')
            for (size_t i = 0; i < sizeof(entities) / sizeof(entities[0]); i++) {
                const size_t n = strlen(entities[i].entity);
                if ((size_t)(end - p) >= n && strncmp(p, entities[i].entity, n) == 0) {
                    c = entities[i].character;
                    p += n - 1;
                    break;
                }
            }
        if (isspace((unsigned char)c)) {
            space = true;
            continue;
        }
        if (space && length > 0 && length + 1 < size)
            text[length++] = ' ';
        space = false;
        if (length + 1 < size)
            text[length++] = c;
    }
    text[length] = '\0';
}

bool html_contains(const char *start, const char *end, const char *needle) {
    const size_t n = strlen(needle);
    for (const char *p = start; p + n <= end; p++)
        if (strncmp(p, needle, n) == 0)
            return true;
    return false;
}

// the value of the login form's csrfmiddlewaretoken (Django's, against cross-site posts): value='...' or value="..."
bool evocloud_token(const char *page, char *token, const size_t size) {
    const char *name = strstr(page, "csrfmiddlewaretoken");
    const char *value = name != NULL ? strstr(name, "value=") : NULL;
    if (value == NULL || value - name > 64)
        return false;
    const char quote = value[6];
    if (quote != '\'' && quote != '"')
        return false;
    const char *start = value + 7, *end = strchr(start, quote);
    if (end == NULL || end == start || (size_t)(end - start) >= size)
        return false;
    memcpy(token, start, (size_t)(end - start));
    token[end - start] = '\0';
    return true;
}

// the alarm list: the table under its "Alarm #" heading, a row an alarm - a marker, its number, level, name, time, and the time it was
// acknowledged or the link to acknowledge it. With none, the page has no table: then the Alarms tab must show no count (it shows one,
// <span class="label ...">N</span>, while any are listed) - a page that's changed isn't taken for "no alarms". true, with evocloud_listed
bool evocloud_parse(const char *page) {
    if (strstr(page, "/logout/") == NULL) {
        snprintf(evocloud_error, sizeof(evocloud_error), "alarms page: not logged in");
        return false;
    }
    char tab[96];
    snprintf(tab, sizeof(tab), "/equipment/alarms/%d/\">", evocloud_equipment);
    const char *tab_start = strstr(page, tab), *tab_end = tab_start != NULL ? strstr(tab_start, "</a>") : NULL;
    if (tab_end == NULL) {
        snprintf(evocloud_error, sizeof(evocloud_error), "alarms page: no Alarms tab");
        return false;
    }
    int tab_count = 0;
    const char *label = strstr(tab_start, "<span");
    if (label != NULL && label < tab_end && (label = strchr(label, '>')) != NULL && label < tab_end)
        tab_count = atoi(label + 1);
    const char *heading = strstr(page, "Alarm #");
    const char *end = heading != NULL ? strstr(heading, "</table>") : NULL;
    if (end == NULL) {
        evocloud_listed_count = 0;
        if (tab_count == 0)
            return true; // none
        snprintf(evocloud_error, sizeof(evocloud_error), "alarms page: no alarm table, but its tab says %d", tab_count);
        return false;
    }
    evocloud_listed_count = 0;
    for (const char *row = strstr(heading, "<tr"); row != NULL && row < end && evocloud_listed_count < EVOCLOUD_LISTED_MAXIMUM; row = strstr(row + 3, "<tr")) {
        const char *row_end = strstr(row, "</tr>");
        if (row_end == NULL || row_end > end)
            row_end = end;
        char cells[6][EVOCLOUD_FIELD_MAXIMUM];
        int cells_count = 0;
        bool acknowledgeable = false;
        for (const char *cell = strstr(row, "<td"); cell != NULL && cell < row_end && cells_count < 6; cell = strstr(cell + 3, "<td")) {
            const char *content = strchr(cell, '>');
            if (content == NULL || content >= row_end)
                break;
            const char *content_end = strstr(content, "</td>");
            if (content_end == NULL || content_end > row_end)
                content_end = row_end;
            if (cells_count == 5)
                acknowledgeable = html_contains(content, content_end, "acknowledge=");
            html_text(content + 1, content_end, cells[cells_count], sizeof(cells[0]));
            cells_count++;
        }
        if (cells_count >= 5 && cells[3][0] != '\0') { // not the heading's row (th)
            evocloud_alarm_t *alarm = &evocloud_listed[evocloud_listed_count++];
            snprintf(alarm->level, sizeof(alarm->level), "%s", cells[2]);
            snprintf(alarm->name, sizeof(alarm->name), "%s", cells[3]);
            snprintf(alarm->time, sizeof(alarm->time), "%s", cells[4]);
            snprintf(alarm->acknowledged, sizeof(alarm->acknowledged), "%s", cells_count > 5 && !acknowledgeable ? cells[5] : "");
        }
    }
    return true;
}

// the timers: the table under its "Day(s)" heading, a row a timer - its number, day(s), time, mode, whether it's active, and its edit
// link. With none, a page without the table but with its New timer button is taken for none (one without either isn't the page). true,
// with evocloud_timers; false with evocloud_timers_error
bool evocloud_timers_parse(const char *page) {
    evocloud_timers_count = 0;
    if (strstr(page, "/logout/") == NULL) {
        snprintf(evocloud_timers_error, sizeof(evocloud_timers_error), "timers page: not logged in");
        return false;
    }
    const char *heading = strstr(page, "<th>Day(s)</th>");
    const char *end = heading != NULL ? strstr(heading, "</table>") : NULL;
    if (end == NULL) {
        if (strstr(page, "New timer") != NULL)
            return true; // none
        snprintf(evocloud_timers_error, sizeof(evocloud_timers_error), "timers page: no timer table");
        return false;
    }
    for (const char *row = strstr(heading, "<tr"); row != NULL && row < end && evocloud_timers_count < EVOCLOUD_TIMERS_MAXIMUM; row = strstr(row + 3, "<tr")) {
        const char *row_end = strstr(row, "</tr>");
        if (row_end == NULL || row_end > end)
            row_end = end;
        char cells[5][EVOCLOUD_FIELD_MAXIMUM];
        int cells_count = 0;
        for (const char *cell = strstr(row, "<td"); cell != NULL && cell < row_end && cells_count < 5; cell = strstr(cell + 3, "<td")) {
            const char *content = strchr(cell, '>');
            if (content == NULL || content >= row_end)
                break;
            const char *content_end = strstr(content, "</td>");
            if (content_end == NULL || content_end > row_end)
                content_end = row_end;
            html_text(content + 1, content_end, cells[cells_count], sizeof(cells[0]));
            cells_count++;
        }
        if (cells_count == 5 && isdigit((unsigned char)cells[0][0])) {
            evocloud_timer_t *timer = &evocloud_timers[evocloud_timers_count++];
            timer->number = atoi(cells[0]);
            snprintf(timer->days, sizeof(timer->days), "%s", cells[1]);
            snprintf(timer->time, sizeof(timer->time), "%s", cells[2]);
            snprintf(timer->mode, sizeof(timer->mode), "%s", cells[3]);
            snprintf(timer->state, sizeof(timer->state), "%s", cells[4]);
        }
    }
    return true;
}

bool evocloud_timer_active(const evocloud_timer_t *timer) {
    return strcasecmp(timer->state, "Active") == 0;
}

// a check: log in, read the alarm list and the timers, log out. true with the list in evocloud_listed; false with evocloud_error. The
// timers: evocloud_timers_ok, with evocloud_timers or evocloud_timers_error
bool evocloud_fetch(void) {
    bool fetched = false;
    evocloud_timers_ok = false;
    evocloud_timers_error[0] = '\0';
    evocloud_page_t page = { calloc(1, 1), 0 };
    CURL *curl = curl_easy_init();
    do {
        if (curl == NULL || page.data == NULL) {
            snprintf(evocloud_error, sizeof(evocloud_error), "can't make a request");
            break;
        }
        struct curl_blob ca = { .data = evocloud_ca, .len = sizeof(evocloud_ca) - 1, .flags = CURL_BLOB_NOCOPY };
        curl_easy_setopt(curl, CURLOPT_CAINFO_BLOB, &ca);
        curl_easy_setopt(curl, CURLOPT_CAPATH, EVOCLOUD_CA_PATH);
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https");
        curl_easy_setopt(curl, CURLOPT_COOKIEFILE, ""); // the cookies in memory: the session, for this check only
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "evoaira100sg3tomqtt");
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, (long)EVOCLOUD_TIMEOUT);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, evocloud_write);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, (void *)&page);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, evocloud_progress);
        long status = 0;
        char login_url[320], token[256], form[1024];
        snprintf(login_url, sizeof(login_url), "%s/login/", evocloud_url);
        if (!evocloud_request(curl, "login page", login_url, NULL, NULL, &page, &status))
            break;
        if (status != 200 || !evocloud_token(page.data, token, sizeof(token))) {
            snprintf(evocloud_error, sizeof(evocloud_error), "login page: HTTP %ld%s", status, status == 200 ? ", no form token" : "");
            break;
        }
        char *email = curl_easy_escape(curl, evocloud_email, 0), *password = curl_easy_escape(curl, evocloud_password, 0), *token_escaped = curl_easy_escape(curl, token, 0);
        int length = -1;
        if (email != NULL && password != NULL && token_escaped != NULL)
            length = snprintf(form, sizeof(form), "csrfmiddlewaretoken=%s&email=%s&password=%s", token_escaped, email, password);
        if (password != NULL)
            explicit_bzero(password, strlen(password));
        curl_free(email);
        curl_free(password);
        curl_free(token_escaped);
        if (length < 0 || (size_t)length >= sizeof(form)) {
            explicit_bzero(form, sizeof(form));
            snprintf(evocloud_error, sizeof(evocloud_error), "login: can't make the form");
            break;
        }
        const bool posted = evocloud_request(curl, "login", login_url, form, login_url, &page, &status);
        explicit_bzero(form, sizeof(form));
        if (!posted)
            break;
        char *redirect = NULL;
        curl_easy_getinfo(curl, CURLINFO_REDIRECT_URL, &redirect);
        if ((status != 302 && status != 303) || redirect == NULL || strstr(redirect, "/login") != NULL) {
            snprintf(evocloud_error, sizeof(evocloud_error), "login refused (HTTP %ld)", status);
            break;
        }
        char url[320];
        snprintf(url, sizeof(url), "%s/equipment/alarms/%d/", evocloud_url, evocloud_equipment);
        if (evocloud_request(curl, "alarms page", url, NULL, NULL, &page, &status)) {
            if (status != 200)
                snprintf(evocloud_error, sizeof(evocloud_error), "alarms page: HTTP %ld", status);
            else
                fetched = evocloud_parse(page.data);
        }
        char alarms_error[sizeof(evocloud_error)]; // the alarms' (the requests after this write theirs there)
        memcpy(alarms_error, evocloud_error, sizeof(alarms_error));
        snprintf(url, sizeof(url), "%s/equipment/timers/%d/", evocloud_url, evocloud_equipment);
        if (!evocloud_request(curl, "timers page", url, NULL, NULL, &page, &status))
            memcpy(evocloud_timers_error, evocloud_error, sizeof(evocloud_timers_error));
        else if (status != 200)
            snprintf(evocloud_timers_error, sizeof(evocloud_timers_error), "timers page: HTTP %ld", status);
        else
            evocloud_timers_ok = evocloud_timers_parse(page.data);
        snprintf(url, sizeof(url), "%s/logout/", evocloud_url);
        evocloud_request(curl, "logout", url, NULL, NULL, &page, &status); // whatever it says: the check is done
        memcpy(evocloud_error, alarms_error, sizeof(evocloud_error));
    } while (false);
    if (curl != NULL)
        curl_easy_cleanup(curl);
    free(page.data);
    if (!evocloud_timers_ok && evocloud_timers_error[0] == '\0') // not reached: the login's error
        memcpy(evocloud_timers_error, evocloud_error, sizeof(evocloud_timers_error));
    return fetched;
}

typedef struct {
    char *data;
    size_t size, length; // length >= size: it didn't fit
} text_t;

void text_add(text_t *text, const char *format, ...) __attribute__((format(printf, 2, 3)));
void text_add(text_t *text, const char *format, ...) {
    if (text->length >= text->size)
        return;
    va_list args;
    va_start(args, format);
    const int n = vsnprintf(text->data + text->length, text->size - text->length, format, args);
    va_end(args);
    text->length = n < 0 ? text->size : text->length + (size_t)n;
}

void text_add_string(text_t *text, const char *string) {
    text_add(text, "\"");
    for (const unsigned char *p = (const unsigned char *)string; *p != '\0'; p++)
        if (*p == '"' || *p == '\\')
            text_add(text, "\\%c", *p);
        else if (*p < 0x20)
            text_add(text, "\\u%04x", *p);
        else
            text_add(text, "%c", *p);
    text_add(text, "\"");
}

const evocloud_alarm_t *evocloud_find(const char *name) {
    for (int i = 0; i < evocloud_listed_count; i++)
        if (strcasecmp(evocloud_listed[i].name, name) == 0)
            return &evocloud_listed[i];
    return NULL;
}

bool evocloud_known(const char *name) {
    for (int i = 0; i < EVOCLOUD_KINDS_COUNT; i++)
        if (strcasecmp(evocloud_kinds[i].name, name) == 0)
            return true;
    for (int i = 0; i < evocloud_others_count; i++)
        if (strcasecmp(evocloud_others[i], name) == 0)
            return true;
    return false;
}

// an alarm: its id (null: not among the kinds), its name, active (listed), and - listed - its level, time, and when acknowledged (or null)
void evocloud_add_alarm(text_t *text, const int id, const char *name, bool *first) {
    const evocloud_alarm_t *alarm = evocloud_find(name);
    text_add(text, "%s{\"id\":", *first ? "" : ",");
    *first = false;
    if (id > 0)
        text_add(text, "%d", id);
    else
        text_add(text, "null");
    text_add(text, ",\"name\":");
    text_add_string(text, name);
    text_add(text, ",\"active\":%s", alarm != NULL ? "true" : "false");
    if (alarm != NULL) {
        text_add(text, ",\"level\":");
        text_add_string(text, alarm->level);
        text_add(text, ",\"time\":");
        text_add_string(text, alarm->time);
        text_add(text, ",\"acknowledged\":");
        if (alarm->acknowledged[0] != '\0')
            text_add_string(text, alarm->acknowledged);
        else
            text_add(text, "null");
    }
    text_add(text, "}");
}

// how many alarms are active: the names listed (an alarm raised again is listed again, each time - acknowledged or not)
int evocloud_active_count(void) {
    int count = 0;
    for (int i = 0; i < evocloud_listed_count; i++) {
        bool earlier = false;
        for (int j = 0; j < i && !earlier; j++)
            earlier = strcasecmp(evocloud_listed[j].name, evocloud_listed[i].name) == 0;
        if (!earlier)
            count++;
    }
    return count;
}

char evocloud_message[8192];

// {"ts", "ok": true, "active": how many alarms are, "listed": the cloud's rows (an alarm raised again is a row again), "alarms": [each kind,
// then each other name seen]} or {"ts", "ok": false, "error"}
void evocloud_publish(const time_t ts, const bool ok) {
    text_t text = { evocloud_message, sizeof(evocloud_message), 0 };
    text_add(&text, "{\"ts\":%lld,\"ok\":%s", (long long)ts, ok ? "true" : "false");
    if (ok) {
        text_add(&text, ",\"active\":%d,\"listed\":%d,\"alarms\":[", evocloud_active_count(), evocloud_listed_count);
        bool first = true;
        for (int i = 0; i < EVOCLOUD_KINDS_COUNT; i++)
            evocloud_add_alarm(&text, evocloud_kinds[i].id, evocloud_kinds[i].name, &first);
        for (int i = 0; i < evocloud_others_count; i++)
            evocloud_add_alarm(&text, 0, evocloud_others[i], &first);
        text_add(&text, "]");
    } else {
        text_add(&text, ",\"error\":");
        text_add_string(&text, evocloud_error);
    }
    text_add(&text, "}");
    if (text.length >= text.size) {
        fprintf(stderr, "evocloud: the alarms' message is longer than %zu, not published\n", sizeof(evocloud_message));
        return;
    }
    mqtt_send_with(evocloud_topic, evocloud_message, (int)text.length, EVOCLOUD_QOS, EVOCLOUD_RETAIN);
    if (debug)
        printf("published '%s': %s\n", evocloud_topic, evocloud_message);
}

// for the journal: each listed alarm, or none
void evocloud_summarise(char *summary, const size_t size) {
    text_t text = { summary, size, 0 };
    summary[0] = '\0';
    if (evocloud_listed_count == 0)
        text_add(&text, "none");
    for (int i = 0; i < evocloud_listed_count; i++) {
        const evocloud_alarm_t *alarm = &evocloud_listed[i];
        text_add(&text, "%s%s (%s, %s, %s%s)", i > 0 ? "; " : "", alarm->name, alarm->level, alarm->time, alarm->acknowledged[0] != '\0' ? "acknowledged " : "not acknowledged", alarm->acknowledged);
    }
}

char evocloud_timers_message[8192];

// {"ts", "ok": true, "count", "timers": [{"number", "days", "time", "mode", "active"}, ...]} or {"ts", "ok": false, "error"}
void evocloud_timers_publish(const time_t ts) {
    text_t text = { evocloud_timers_message, sizeof(evocloud_timers_message), 0 };
    text_add(&text, "{\"ts\":%lld,\"ok\":%s", (long long)ts, evocloud_timers_ok ? "true" : "false");
    if (evocloud_timers_ok) {
        text_add(&text, ",\"count\":%d,\"timers\":[", evocloud_timers_count);
        for (int i = 0; i < evocloud_timers_count; i++) {
            const evocloud_timer_t *timer = &evocloud_timers[i];
            text_add(&text, "%s{\"number\":%d,\"days\":", i > 0 ? "," : "", timer->number);
            text_add_string(&text, timer->days);
            text_add(&text, ",\"time\":");
            text_add_string(&text, timer->time);
            text_add(&text, ",\"mode\":");
            text_add_string(&text, timer->mode);
            text_add(&text, ",\"active\":%s}", evocloud_timer_active(timer) ? "true" : "false");
        }
        text_add(&text, "]");
    } else {
        text_add(&text, ",\"error\":");
        text_add_string(&text, evocloud_timers_error);
    }
    text_add(&text, "}");
    if (text.length >= text.size) {
        fprintf(stderr, "evocloud: the timers' message is longer than %zu, not published\n", sizeof(evocloud_timers_message));
        return;
    }
    mqtt_send_with(evocloud_timers_topic, evocloud_timers_message, (int)text.length, EVOCLOUD_QOS, EVOCLOUD_RETAIN);
    if (debug)
        printf("published '%s': %s\n", evocloud_timers_topic, evocloud_timers_message);
}

// for the journal: each timer (the cloud's state when it isn't "Active"), or none
void evocloud_timers_summarise(char *summary, const size_t size) {
    text_t text = { summary, size, 0 };
    summary[0] = '\0';
    if (evocloud_timers_count == 0)
        text_add(&text, "none");
    for (int i = 0; i < evocloud_timers_count; i++) {
        const evocloud_timer_t *timer = &evocloud_timers[i];
        text_add(&text, "%s#%d %s %s %s", i > 0 ? "; " : "", timer->number, timer->days, timer->time, timer->mode);
        if (!evocloud_timer_active(timer))
            text_add(&text, " (%s)", timer->state[0] != '\0' ? timer->state : "not active");
    }
}

char evocloud_timers_summary_last[1024] = "";
bool evocloud_timers_failing = false;

// published each check; a line when they change, when they can't be read (only if the alarms could: else the alarms' line says why),
// and when they can be again
void evocloud_timers_report(const time_t ts, const bool alarms_fetched) {
    evocloud_timers_publish(ts);
    if (!evocloud_timers_ok) {
        if (!evocloud_timers_failing && alarms_fetched)
            fprintf(stderr, "evocloud: can't read the timers (%s), will try again at the next check\n", evocloud_timers_error);
        evocloud_timers_failing = true;
        return;
    }
    char summary[sizeof(evocloud_timers_summary_last)];
    evocloud_timers_summarise(summary, sizeof(summary));
    if (evocloud_timers_failing || strcmp(summary, evocloud_timers_summary_last) != 0)
        printf("evocloud: timers: %s\n", summary);
    memcpy(evocloud_timers_summary_last, summary, sizeof(evocloud_timers_summary_last));
    evocloud_timers_failing = false;
}

char evocloud_summary_last[1024] = "";
bool evocloud_failing = false;
time_t evocloud_checked = 0, evocloud_next = 0; // the last check (whatever its outcome), and the next

// a line when the alarms change, when a check fails, and when one succeeds again
void evocloud_check(const time_t ts) {
    const bool fetched = evocloud_fetch();
    if (evocloud_running != NULL && !*evocloud_running)
        return; // stopped during it: no verdict
    evocloud_checked = ts;
    evocloud_timers_report(ts, fetched);
    if (!fetched) {
        evocloud_publish(ts, false);
        if (!evocloud_failing)
            fprintf(stderr, "evocloud: can't check the alarms (%s), will try again at the next check\n", evocloud_error);
        evocloud_failing = true;
        return;
    }
    for (int i = 0; i < evocloud_listed_count; i++)
        if (!evocloud_known(evocloud_listed[i].name) && evocloud_others_count < EVOCLOUD_OTHERS_MAXIMUM)
            snprintf(evocloud_others[evocloud_others_count++], sizeof(evocloud_others[0]), "%s", evocloud_listed[i].name);
    evocloud_publish(ts, true);
    char summary[sizeof(evocloud_summary_last)];
    evocloud_summarise(summary, sizeof(summary));
    if (evocloud_failing)
        printf("evocloud: the alarms can be checked again\n");
    if (evocloud_failing || strcmp(summary, evocloud_summary_last) != 0)
        printf("evocloud: alarms: %s\n", summary);
    memcpy(evocloud_summary_last, summary, sizeof(evocloud_summary_last));
    evocloud_failing = false;
}

// -----------------------------------------------------------------------------------------------------------------------------------------
// requests: the unit's registers directly (holding, FC 03/06; input, FC 04), its values afresh, the cloud's alarms now
// -----------------------------------------------------------------------------------------------------------------------------------------

static const request_op_t request_ops[] = {
    { "refresh", "", "read the values now, and publish them", false },
    { "mode", "mode (Stop, Economy, Comfort, Forced, Overpressure Time, Forced Time)", "set its operating mode (Various.Mode.Current), read it back, and publish the values", true },
    { "eco", "on (true, false)", "its ECO function on or off (Functions.ECO.Mode), read back, and the values published", true },
    { "winter", "on (true, false)", "its winter function on or off (Functions.WinterOperation.Mode), read back, and the values published", true },
    { "timer", "on (true, false)", "its timers on or off (Various.Mode.Timer: run by them), read back, and the values published", true },
    { "modbus-read", "register, count (1..256) | registers [..]; input (true: FC 04)", "read registers, one at a time (an unimplemented one: its error)", false },
    { "modbus-write", "register, value (-32768..65535)", "write a holding register (FC 06), then read it back", true },
    { "clock", "", "set the unit's clock (its timers run on it) to the local time now - as it is every clock-interval", true },
    { "cloud-check", "", "check the cloud's alarms now, and publish them", false },
};

// the settings set by name (the console's, huustool's): the operating mode chosen (Various.Mode.Current; what the unit is doing is mode,
// Measure.op_mode.current), and its ECO and winter functions. The modes as the unit's panel and its cloud offer them, and their timed
// ones (Overpressure Time: for Functions.Over_Pressure_Timer_Time, 460 - 15 min; Forced Time: for Functions.Forced_Timer_Time, 461 - 120
// min; then back) - the others are the unit's own (its timers' programmes, external inputs); modbus-write still writes any
#define SETTING_MODE_REGISTER   1010 // Various.Mode.Current: MODE_NAMES
#define SETTING_ECO_REGISTER    400  // Functions.ECO.Mode: 0 Off, 1 On
#define SETTING_WINTER_REGISTER 455  // Functions.WinterOperation.Mode: 0 Off, 1 On
#define SETTING_TIMER_REGISTER  1016 // Various.Mode.Timer: 0 Off, 1 On - the unit run by its timers (their mode: "Timer Economy", …)
static const int SETTING_MODES[] = { 1, 2, 3, 4, 5, 6 }; // Stop, Economy, Comfort, Forced, Overpressure Time, Forced Time
#define SETTING_MODES_COUNT (int)(sizeof(SETTING_MODES) / sizeof(SETTING_MODES[0]))

// one register: {"register","value","signed"} or {"register","error"}; false if the connection itself failed (no answer from the unit)
static bool request_read_one(modbus_t *ctx, const int address, const bool input, cJSON *values) {
    uint16_t raw;
    cJSON *item = cJSON_CreateObject();
    cJSON_AddNumberToObject(item, "register", address);
    const int read = input ? modbus_read_input_registers(ctx, address, 1, &raw) : modbus_read_registers(ctx, address, 1, &raw);
    const int failure = errno;
    cJSON_AddItemToArray(values, item);
    if (read == 1) {
        cJSON_AddNumberToObject(item, "value", raw);
        cJSON_AddNumberToObject(item, "signed", (int16_t)raw);
        return true;
    }
    cJSON_AddStringToObject(item, "error", modbus_strerror(failure));
    return failure > MODBUS_ENOBASE && failure <= EMBXGTAR; // an exception: the unit answered (an illegal address, say)
}

static bool request_modbus_read(const cJSON *request, cJSON *result, char *error, const size_t error_size) {
    int addresses[REQUEST_REGISTERS_MAXIMUM], count = 0;
    const cJSON *list = cJSON_GetObjectItemCaseSensitive(request, "registers");
    if (cJSON_IsArray(list)) {
        const cJSON *each;
        cJSON_ArrayForEach(each, list) {
            if (!cJSON_IsNumber(each) || each->valuedouble < 0 || each->valuedouble > 65535 || count >= REQUEST_REGISTERS_MAXIMUM) {
                snprintf(error, error_size, "registers: up to %d addresses, 0..65535", REQUEST_REGISTERS_MAXIMUM);
                return false;
            }
            addresses[count++] = (int)each->valuedouble;
        }
    } else {
        int first, n = 1;
        if (!request_integer(request, "register", 0, 65535, &first, error, error_size))
            return false;
        if (cJSON_GetObjectItemCaseSensitive(request, "count") != NULL && !request_integer(request, "count", 1, REQUEST_REGISTERS_MAXIMUM, &n, error, error_size))
            return false;
        for (int i = 0; i < n && first + i <= 65535; i++)
            addresses[count++] = first + i;
    }
    const bool input = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(request, "input"));
    modbus_t *ctx = evoair_open();
    if (ctx == NULL) {
        snprintf(error, error_size, "can't connect to %s:%d: %s", evoair_host, evoair_port, evoair_error);
        return false;
    }
    cJSON_AddNumberToObject(result, "function", input ? 4 : 3);
    cJSON *values = cJSON_AddArrayToObject(result, "values");
    int lost = 0, i;
    for (i = 0; i < count && lost < FAILURES_MAXIMUM; i++) {
        if (request_read_one(ctx, addresses[i], input, values)) {
            lost = 0;
            continue;
        }
        lost++;
        // no answer in time: its answer may yet come, and be taken for the next one's ("Invalid data") - so a new connection
        evoair_close(ctx);
        if ((ctx = evoair_open()) == NULL) {
            lost = FAILURES_MAXIMUM;
            i++;
            break;
        }
    }
    if (ctx != NULL)
        evoair_close(ctx);
    if (lost >= FAILURES_MAXIMUM) {
        cJSON_AddBoolToObject(result, "incomplete", true);
        cJSON_AddStringToObject(result, "reason", "the unit stopped answering");
        if (i == lost) {
            snprintf(error, error_size, "the unit doesn't answer (%d reads)", lost);
            return false;
        }
    }
    return true;
}

// a holding register written (FC 06), and read back: {"register","value","readback"} (or "readback_error")
static bool evoair_write(const int address, const int value, cJSON *result, char *error, const size_t error_size) {
    modbus_t *ctx = evoair_open();
    if (ctx == NULL) {
        snprintf(error, error_size, "can't connect to %s:%d: %s", evoair_host, evoair_port, evoair_error);
        return false;
    }
    const uint16_t raw = (uint16_t)(value & 0xFFFF);
    uint16_t back;
    bool ok = false;
    if (modbus_write_register(ctx, address, raw) != 1)
        snprintf(error, error_size, "register %d: %s", address, modbus_strerror(errno));
    else {
        ok = true;
        cJSON_AddNumberToObject(result, "register", address);
        cJSON_AddNumberToObject(result, "value", raw);
        if (modbus_read_registers(ctx, address, 1, &back) == 1)
            cJSON_AddNumberToObject(result, "readback", back);
        else
            cJSON_AddStringToObject(result, "readback_error", modbus_strerror(errno));
    }
    evoair_close(ctx);
    return ok;
}

// The unit's clock (its timers run on it): set to the local time (the host's zone, or clock-zone), as seconds since 1970 - the unit
// shows and runs on the epoch as given, with no zone of its own (System_settings.SetTime.GMT, 5120, changes nothing seen). Both words
// at once (FC 16); else one at a time (FC 06, low then high: that works too). Can't be read back: the register reads 0.
time_t clock_set_last = 0, clock_next = 0;
char clock_error[128] = "";
static bool clock_set(cJSON *result, char *error, const size_t error_size) {
    const time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    const long long local = (long long)now + tm.tm_gmtoff;
    const uint16_t words[2] = { (uint16_t)(local & 0xFFFF), (uint16_t)((local >> 16) & 0xFFFF) };
    modbus_t *ctx = evoair_open();
    if (ctx == NULL) {
        snprintf(error, error_size, "can't connect to %s:%d: %s", evoair_host, evoair_port, evoair_error);
        return false;
    }
    bool ok = modbus_write_registers(ctx, CLOCK_REGISTER, 2, words) == 2;
    const char *how = "FC 16";
    if (!ok) {
        ok = modbus_write_register(ctx, CLOCK_REGISTER, words[0]) == 1 && modbus_write_register(ctx, CLOCK_REGISTER + 1, words[1]) == 1;
        how = "FC 06";
        if (!ok)
            snprintf(error, error_size, "register %d: %s", CLOCK_REGISTER, modbus_strerror(errno));
    }
    evoair_close(ctx);
    if (!ok)
        return false;
    char text[32];
    strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &tm);
    clock_set_last = now;
    if (result != NULL) {
        cJSON_AddStringToObject(result, "time", text);
        cJSON_AddNumberToObject(result, "offset", (double)tm.tm_gmtoff);
        cJSON_AddStringToObject(result, "how", how);
    }
    printf("evoair: clock set to %s (%s, UTC%+ld s, %s)\n", text, tm.tm_zone, (long)tm.tm_gmtoff, how);
    return true;
}

static bool request_clock(cJSON *result, char *error, const size_t error_size) {
    return clock_set(result, error, error_size);
}

static bool request_modbus_write(const cJSON *request, cJSON *result, char *error, const size_t error_size) {
    int address, value;
    if (!request_integer(request, "register", 0, 65535, &address, error, error_size) || !request_integer(request, "value", -32768, 65535, &value, error, error_size))
        return false;
    return evoair_write(address, value, result, error, error_size);
}

// a setting written by name, read back, and the values read and published afresh (evoair/state has it at once): its result, with
// "state" (or "state_error": the setting's written all the same)
static bool request_setting(const int address, const int value, cJSON *result, char *error, const size_t error_size) {
    if (!evoair_write(address, value, result, error, error_size))
        return false;
    if (evoair_publish(time(NULL))) {
        cJSON *state = cJSON_Parse(evoair_message);
        if (state != NULL)
            cJSON_AddItemToObject(result, "state", state);
    } else
        cJSON_AddStringToObject(result, "state_error", evoair_error);
    return true;
}

static bool request_mode(const cJSON *request, cJSON *result, char *error, const size_t error_size) {
    const cJSON *mode = cJSON_GetObjectItemCaseSensitive(request, "mode");
    char choices[128] = "";
    for (int i = 0; i < SETTING_MODES_COUNT; i++)
        snprintf(choices + strlen(choices), sizeof(choices) - strlen(choices), "%s%s", i > 0 ? ", " : "", MODE_NAMES[SETTING_MODES[i]]);
    for (int i = 0; cJSON_IsString(mode) && i < SETTING_MODES_COUNT; i++)
        if (strcasecmp(mode->valuestring, MODE_NAMES[SETTING_MODES[i]]) == 0) {
            cJSON_AddStringToObject(result, "mode", MODE_NAMES[SETTING_MODES[i]]);
            return request_setting(SETTING_MODE_REGISTER, SETTING_MODES[i], result, error, error_size);
        }
    snprintf(error, error_size, "mode: one of %s", choices);
    return false;
}

static bool request_switch(const cJSON *request, const int address, cJSON *result, char *error, const size_t error_size) {
    const cJSON *on = cJSON_GetObjectItemCaseSensitive(request, "on");
    if (!cJSON_IsBool(on)) {
        snprintf(error, error_size, "on: true or false");
        return false;
    }
    cJSON_AddBoolToObject(result, "on", cJSON_IsTrue(on));
    return request_setting(address, cJSON_IsTrue(on) ? 1 : 0, result, error, error_size);
}

static bool request_handle(const char *op, const cJSON *request, cJSON *result, char *error, const size_t error_size) {
    if (strcmp(op, "refresh") == 0) {
        if (!evoair_publish(time(NULL))) {
            snprintf(error, error_size, "can't read the unit: %s", evoair_error);
            return false;
        }
        cJSON *state = cJSON_Parse(evoair_message);
        if (state != NULL)
            cJSON_AddItemToObject(result, "state", state);
        return true;
    }
    if (strcmp(op, "mode") == 0)
        return request_mode(request, result, error, error_size);
    if (strcmp(op, "eco") == 0)
        return request_switch(request, SETTING_ECO_REGISTER, result, error, error_size);
    if (strcmp(op, "winter") == 0)
        return request_switch(request, SETTING_WINTER_REGISTER, result, error, error_size);
    if (strcmp(op, "timer") == 0)
        return request_switch(request, SETTING_TIMER_REGISTER, result, error, error_size);
    if (strcmp(op, "modbus-read") == 0)
        return request_modbus_read(request, result, error, error_size);
    if (strcmp(op, "clock") == 0)
        return request_clock(result, error, error_size);
    if (strcmp(op, "modbus-write") == 0)
        return request_modbus_write(request, result, error, error_size);
    if (strcmp(op, "cloud-check") == 0) {
        if (!evocloud_enabled) {
            snprintf(error, error_size, "the cloud isn't checked here (no evocloud-email and evocloud-password)");
            return false;
        }
        evocloud_check(time(NULL));
        cJSON_AddBoolToObject(result, "ok", !evocloud_failing);
        if (evocloud_failing)
            cJSON_AddStringToObject(result, "error", evocloud_error);
        else {
            cJSON_AddNumberToObject(result, "active", evocloud_active_count());
            cJSON_AddNumberToObject(result, "listed", evocloud_listed_count);
        }
        if (evocloud_timers_ok)
            cJSON_AddNumberToObject(result, "timers", evocloud_timers_count);
        else
            cJSON_AddStringToObject(result, "timers_error", evocloud_timers_error);
        return true;
    }
    snprintf(error, error_size, "no op '%s'", op);
    return false;
}

// ping's: how the unit's Modbus and the cloud's checks are doing
static void request_ping_link(cJSON *result) {
    cJSON *link = cJSON_AddObjectToObject(result, "link");
    cJSON *modbus = cJSON_AddObjectToObject(link, "modbus");
    char where[160];
    snprintf(where, sizeof(where), "%s:%d unit %d", evoair_host, evoair_port, evoair_unit);
    cJSON_AddStringToObject(modbus, "device", where);
    cJSON_AddNumberToObject(modbus, "interval", interval);
    cJSON_AddBoolToObject(modbus, "ok", evoair_read_last != 0 && evoair_failing_since == 0);
    if (evoair_read_last != 0)
        cJSON_AddNumberToObject(modbus, "last", (double)evoair_read_last);
    if (evoair_failing_since != 0) {
        cJSON_AddNumberToObject(modbus, "failing_since", (double)evoair_failing_since);
        cJSON_AddStringToObject(modbus, "error", evoair_error);
    }
    cJSON *clock = cJSON_AddObjectToObject(link, "clock");
    cJSON_AddNumberToObject(clock, "interval", clock_interval);
    if (clock_set_last != 0)
        cJSON_AddNumberToObject(clock, "last", (double)clock_set_last);
    if (clock_error[0] != '\0')
        cJSON_AddStringToObject(clock, "error", clock_error);
    cJSON *cloud = cJSON_AddObjectToObject(link, "cloud");
    cJSON_AddBoolToObject(cloud, "enabled", evocloud_enabled);
    if (evocloud_enabled) {
        cJSON_AddNumberToObject(cloud, "interval", evocloud_interval);
        cJSON_AddBoolToObject(cloud, "ok", evocloud_checked != 0 && !evocloud_failing);
        if (evocloud_checked != 0)
            cJSON_AddNumberToObject(cloud, "last", (double)evocloud_checked);
        if (evocloud_next != 0)
            cJSON_AddNumberToObject(cloud, "next", (double)evocloud_next);
        if (evocloud_failing)
            cJSON_AddStringToObject(cloud, "error", evocloud_error);
        else if (evocloud_checked != 0)
            cJSON_AddNumberToObject(cloud, "active", evocloud_listed_count);
        if (evocloud_checked != 0) {
            if (evocloud_timers_ok)
                cJSON_AddNumberToObject(cloud, "timers", evocloud_timers_count);
            else
                cJSON_AddStringToObject(cloud, "timers_error", evocloud_timers_error);
        }
    }
}

void message_receive(const char *topic, const char *payload, const int length) {
    request_receive(topic, payload, length);
}

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

// on the clock: interval 60 = at :00 each minute; a line when the unit stops answering, and when it answers again. The cloud's alarms
// after the first read, then on their own clock (evocloud-interval 10800: 00:00, 03:00, ... UTC), each after that minute's read
void execute(volatile bool *running) {
    printf("executing (host='%s', port=%d, unit=%d, timeout=%d ms, interval=%d seconds, topic='%s')\n", evoair_host, evoair_port, evoair_unit, evoair_timeout, interval, mqtt_topic_state);
    if (evocloud_enabled)
        printf("evocloud: the alarms and timers every %d seconds (%s, equipment %d), topics='%s', '%s'\n", evocloud_interval, evocloud_url, evocloud_equipment, evocloud_topic, evocloud_timers_topic);
    else
        printf("evocloud: the alarms and timers aren't checked (no evocloud-email and evocloud-password, or evocloud-interval 0)\n");
    if (clock_interval > 0)
        printf("clock: the unit's set to the local time (%s) at the start and every %d seconds\n", *clock_zone ? clock_zone : "the host's zone", clock_interval);
    evocloud_running = running;
    while (*running) {
        const time_t now = time(NULL), next = (now / interval + 1) * interval;
        while (*running && time(NULL) < next) { // waiting: the requests answered meanwhile
            request_poll(request_handle, request_ping_link);
            mqtt_poll();
            usleep(REQUEST_POLL_MS * 1000);
        }
        if (!*running)
            break;
        if (evoair_publish(next)) {
            if (evoair_failing_since != 0)
                printf("evoair: answers again, after %lld seconds\n", (long long)(next - evoair_failing_since));
            evoair_failing_since = 0;
        } else if (evoair_failing_since == 0) {
            fprintf(stderr, "evoair: can't be read (%s:%d: %s), will retry every %d seconds\n", evoair_host, evoair_port, evoair_error, interval);
            evoair_failing_since = next;
        }
        if (clock_interval > 0 && *running && evoair_failing_since == 0 && time(NULL) >= clock_next) {
            if (clock_set(NULL, clock_error, sizeof(clock_error)))
                clock_next = time(NULL) + clock_interval, clock_error[0] = '\0';
            else {
                fprintf(stderr, "evoair: clock: %s (again next read)\n", clock_error);
                clock_next = time(NULL) + interval;
            }
        }
        if (evocloud_enabled && *running && time(NULL) >= evocloud_next) {
            evocloud_check(time(NULL));
            evocloud_next = (time(NULL) / evocloud_interval + 1) * evocloud_interval;
        }
    }
}

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

volatile bool running = true;

void signal_handler(int sig __attribute__((unused))) {
    if (running) {
        printf("stopping\n");
        running = false;
    }
}

int main(int argc, const char **argv) {
    setbuf(stdout, NULL);
    printf("starting\n");
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    if (!config(argc, argv)) {
        fprintf(stderr, "failed to load config\n");
        return EXIT_FAILURE;
    }
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        fprintf(stderr, "failed to start curl\n");
        return EXIT_FAILURE;
    }
    if (!mqtt_begin(&mqtt_config) || !mqtt_message_callback_register(message_receive) || !request_begin(MQTT_CLIENT_DEFAULT, mqtt_topic, request_ops, (int)(sizeof(request_ops) / sizeof(request_ops[0])), requests, debug)) {
        fprintf(stderr, "failed to connect mqtt\n");
        mqtt_end();
        curl_global_cleanup();
        return EXIT_FAILURE;
    }
    execute(&running);
    mqtt_end();
    curl_global_cleanup();
    printf("stopped\n");
    return EXIT_SUCCESS;
}

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------
