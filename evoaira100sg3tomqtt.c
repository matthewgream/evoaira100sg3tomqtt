// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

/**
 * EvoAir A100S G3 to MQTT: read the ventilation unit's live values (Acetec EvoAir A100S G3, Modbus TCP) every interval - its operating
 * mode, the supply, exhaust and outdoor air temperatures, the supply and exhaust fan capacities - and publish them as one JSON object
 */

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <modbus.h>

#define MQTT_CONNECT_TIMEOUT 60
#define MQTT_PUBLISH_QOS     0
#define MQTT_PUBLISH_RETAIN  false
#include "include/mqtt_linux.h"

#include "include/config_linux.h"

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

#define CONFIG_FILE_DEFAULT "evoaira100sg3tomqtt.cfg"

#define EVOAIR_HOST_DEFAULT "evoair.local"
#define EVOAIR_PORT_DEFAULT 502
#define EVOAIR_UNIT_DEFAULT 1
#define EVOAIR_TIMEOUT_MS   1500
#define INTERVAL_DEFAULT    60

#define MQTT_SERVER_DEFAULT "mqtt://localhost"
#define MQTT_CLIENT_DEFAULT "evoaira100sg3tomqtt"
#define MQTT_TOPIC_DEFAULT  "sensors/evoair"

#define FAILURES_MAXIMUM    3 // reads failing in a row: the connection's gone, nothing published this time

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

// the unit's live values: its "Measure.*" properties, where the property id is the 0-based holding register (FC 03). Read one at a time:
// the unit fails a block read that spans an address it doesn't implement. Labels as the unit's own (English) web interface shows them.

static const char *const MODE_NAMES[] = { "Standby",          "Stop",       "Economy",    "Comfort",   "Forced",        "Overpressure Time", "Forced Time",  "External Fire",    "External Stop",    "External Economy",   "External Comfort",
                                          "External Forced",  "External 1", "External 2", "Timer Off", "Timer Economy", "Timer Comfort",     "Timer Forced", "Timer External 1", "Timer External 2", "Timer Economy AirQ", "Timer Comfort AirQ",
                                          "Timer Forced AirQ" };
static const char *const MODE_EXTRA_NAMES[] = { "Off", "Defrost", "Keep Warm", "Freeze Protection", "Cool Recovery", "Free Cooling", "ReserveRun", "Moisture reduction", "Winter Mode", "De-icing", "VVX Check", "Startup", "Presence" };

typedef enum { VALUE_ENUM, VALUE_TENTHS, VALUE_INTEGER } value_type_t;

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
};
#define EVOAIR_REGISTERS_COUNT (int)(sizeof(evoair_registers) / sizeof(evoair_registers[0]))

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

const struct option config_options[] = {
    { "config", required_argument, 0, 0 },      // config
    { "mqtt-server", required_argument, 0, 0 }, // mqtt
    { "mqtt-client", required_argument, 0, 0 }, // mqtt
    { "mqtt-topic", required_argument, 0, 0 },  // mqtt
    { "evoair-host", required_argument, 0, 0 }, // evoair
    { "evoair-port", required_argument, 0, 0 }, // evoair
    { "evoair-unit", required_argument, 0, 0 }, // evoair
    { "interval", required_argument, 0, 0 },    // interval
    { "debug", required_argument, 0, 0 },       // debug
    { 0, 0, 0, 0 },
};

bool debug = false;
MqttConfig mqtt_config;
const char *mqtt_topic;
const char *evoair_host;
int evoair_port;
int evoair_unit;
int interval;

bool config(const int argc, const char *argv[]) {
    if (!config_load(CONFIG_FILE_DEFAULT, argc, argv, config_options))
        return false;
    debug = config_get_bool("debug", false);
    mqtt_config.server = config_get_string("mqtt-server", MQTT_SERVER_DEFAULT);
    mqtt_config.client = config_get_string("mqtt-client", MQTT_CLIENT_DEFAULT);
    mqtt_config.debug = debug;
    mqtt_topic = config_get_string("mqtt-topic", MQTT_TOPIC_DEFAULT);
    evoair_host = config_get_string("evoair-host", EVOAIR_HOST_DEFAULT);
    evoair_port = config_get_integer("evoair-port", EVOAIR_PORT_DEFAULT);
    evoair_unit = config_get_integer("evoair-unit", EVOAIR_UNIT_DEFAULT);
    interval = config_get_integer("interval", INTERVAL_DEFAULT);
    if (interval < 1)
        interval = 1;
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
    modbus_set_response_timeout(ctx, (uint32_t)(EVOAIR_TIMEOUT_MS / 1000), (uint32_t)((EVOAIR_TIMEOUT_MS % 1000) * 1000));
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

// a value as JSON: a label for an enum (its number if the unit reports one it doesn't list), a number otherwise
void evoair_format(const evoair_register_t *reg, const uint16_t raw, char *text, const size_t size) {
    const int value = (int16_t)raw;
    switch (reg->type) {
    case VALUE_ENUM:
        if (value >= 0 && value < reg->labels_count)
            snprintf(text, size, "\"%s\"", reg->labels[value]);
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
        if (modbus_read_registers(ctx, reg->address, 1, &raw) == 1) {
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
    mqtt_send(mqtt_topic, evoair_message, length);
    if (debug)
        printf("published '%s': %s\n", mqtt_topic, evoair_message);
    return true;
}

// on the clock: interval 60 = at :00 each minute; a line when the unit stops answering, and when it answers again
void execute(volatile bool *running) {
    printf("executing (host='%s', port=%d, unit=%d, interval=%d seconds, topic='%s')\n", evoair_host, evoair_port, evoair_unit, interval, mqtt_topic);
    time_t failing_since = 0;
    while (*running) {
        const time_t now = time(NULL), next = (now / interval + 1) * interval;
        while (*running && time(NULL) < next)
            sleep(1);
        if (!*running)
            break;
        if (evoair_publish(next)) {
            if (failing_since != 0)
                printf("evoair: answers again, after %lld seconds\n", (long long)(next - failing_since));
            failing_since = 0;
        } else if (failing_since == 0) {
            fprintf(stderr, "evoair: can't be read (%s:%d: %s), will retry every %d seconds\n", evoair_host, evoair_port, evoair_error, interval);
            failing_since = next;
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
    if (!mqtt_begin(&mqtt_config)) {
        fprintf(stderr, "failed to connect mqtt\n");
        return EXIT_FAILURE;
    }
    execute(&running);
    mqtt_end();
    printf("stopped\n");
    return EXIT_SUCCESS;
}

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------
