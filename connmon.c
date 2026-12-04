// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

#include <arpa/inet.h>
#include <ctype.h>
#include <ifaddrs.h>
#include <json-c/json.h>
#include <math.h>
#include <netdb.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "include/util_linux.h"

#define MQTT_CONNECT_TIMEOUT 60
#define MQTT_PUBLISH_QOS     0
#define MQTT_PUBLISH_RETAIN  true
#include "include/mqtt_linux.h"

#define CONFIG_MAX_ENTRIES 48
#include "include/config_linux.h"

#include "include/http_linux.h"

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

#define CONFIG_FILE_DEFAULT               "connmon.cfg"

#define CLOUDFLARE_CHECK_PERIOD_DEFAULT   0
#define UPNP_CHECK_PERIOD_DEFAULT         0
#define CONNECTIVITY_CHECK_PERIOD_DEFAULT 60
#define HEARTBEAT_PERIOD_DEFAULT          60

#define MQTT_SERVER_DEFAULT               ""
#define MQTT_CLIENT_DEFAULT               "connmon"
#define MQTT_TOPIC_PREFIX_DEFAULT         "system/connect"

#define MAX_UPNP_MAPPINGS                 10

#define IP_ADDRESS_URL                    "https://api.ipify.org"

#define PERFORMANCE_URL_DEFAULT           "https://speed.cloudflare.com"
#define PERFORMANCE_DURATION_DEFAULT      10 // s, each way
#define PERFORMANCE_DURATION_MIN          4
#define PERFORMANCE_DURATION_MAX          60
#define PERFORMANCE_STREAMS_DEFAULT       6
#define MAX_PERFORMANCE_STREAMS           16
#define MAX_PERFORMANCE_TIMES             24
#define PERFORMANCE_WARMUP                2.0      // s at the start of each way not counted: the connections are still speeding up
#define PERFORMANCE_REQUEST_BYTES         50000000 // each request, each way (Cloudflare refuses a download of 100 MB or more)
#define PERFORMANCE_IDLE_SAMPLES          10
#define PERFORMANCE_PROBE_INTERVAL        0.25 // s between latency probes under load
#define PERFORMANCE_PROBES_MAX            256
#define PERFORMANCE_WINDOW                300 // s after a time of day in which it still starts (a check running late, or a start just after)

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

#define PRINTF_ERROR                      printf_stderr
#define PRINTF_INFO                       printf_stdout

void printf_stdout(const char *format, ...) {
    va_list args;
    va_start(args, format);
    vfprintf(stdout, format, args);
    va_end(args);
}

void printf_stderr(const char *format, ...) {
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
}

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

const struct option config_options[] = {
    { "config", required_argument, 0, 0 },
    { "cloudflare-check-period", required_argument, 0, 0 },
    { "cloudflare-verbose", required_argument, 0, 0 },
    { "cloudflare-dns-name", required_argument, 0, 0 },
    { "cloudflare-zone-id", required_argument, 0, 0 },
    { "cloudflare-token", required_argument, 0, 0 },
    { "upnp-check-period", required_argument, 0, 0 },
    { "upnp-verbose", required_argument, 0, 0 },
    { "upnp-service", required_argument, 0, 0 },
    { "upnp-port-external", required_argument, 0, 0 },
    { "upnp-port-internal", required_argument, 0, 0 },
    { "upnp-protocol", required_argument, 0, 0 },
    { "connectivity-check-period", required_argument, 0, 0 },
    { "connectivity-verbose", required_argument, 0, 0 },
    { "connectivity-url", required_argument, 0, 0 },
    { "performance-check-times", required_argument, 0, 0 },
    { "performance-verbose", required_argument, 0, 0 },
    { "performance-url", required_argument, 0, 0 },
    { "performance-duration", required_argument, 0, 0 },
    { "performance-streams", required_argument, 0, 0 },
    { "heartbeat-period", required_argument, 0, 0 },
    { "heartbeat-verbose", required_argument, 0, 0 },
    { "mqtt-server", required_argument, 0, 0 },
    { "mqtt-client", required_argument, 0, 0 },
    { "mqtt-topic-prefix", required_argument, 0, 0 },
    { 0, 0, 0, 0 },
};

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

typedef struct {
    const char *dns_name;
    const char *zone_id;
    const char *token;
    bool enabled;
    bool verbose;
} cloudflare_config_t;

typedef struct {
    const char *service;
    int port_external;
    int port_internal;
    const char *protocol;
} upnp_mapping_t;

typedef struct {
    upnp_mapping_t mappings[MAX_UPNP_MAPPINGS];
    int count;
    bool enabled;
    bool verbose;
} upnp_config_t;

typedef struct {
    const char *url;
    bool enabled;
    bool verbose;
} connectivity_config_t;

typedef struct {
    const char *url;
    int times[MAX_PERFORMANCE_TIMES]; // minutes past local midnight
    int count;
    int duration;
    int streams;
    bool enabled;
    bool verbose;
} performance_config_t;

typedef struct {
    bool enabled;
    bool verbose;
} heartbeat_config_t;

typedef struct {
    int cloudflare_check_period;
    int upnp_check_period;
    int connectivity_check_period;
    int heartbeat_period;
} timing_config_t;

cloudflare_config_t cloudflare_config;
upnp_config_t upnp_config;
connectivity_config_t connectivity_config;
performance_config_t performance_config;
heartbeat_config_t heartbeat_config;
timing_config_t timing_config;
MqttConfig mqtt_config;
const char *mqtt_topic_prefix;
bool mqtt_enabled;
char hostname[256];

volatile bool running = true;

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

static bool get_public_ip(char *string, size_t length) {
    return http_get(IP_ADDRESS_URL, string, length);
}

static bool get_local_ip(char *string, size_t length) {
    struct ifaddrs *ifaddr, *ifa;
    if (getifaddrs(&ifaddr) == -1)
        return false;
    for (ifa = ifaddr; ifa != NULL; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == NULL)
            continue;
        if (ifa->ifa_addr->sa_family == AF_INET) {
            struct sockaddr_in *addr = (struct sockaddr_in *)ifa->ifa_addr;
            char ip[INET_ADDRSTRLEN];
            if (inet_ntop(AF_INET, &addr->sin_addr, ip, sizeof(ip)) != NULL && (strncmp(ip, "192.", 4) == 0 || strncmp(ip, "10.", 3) == 0)) {
                freeifaddrs(ifaddr);
                strncpy(string, ip, length);
                return true;
            }
        }
    }
    freeifaddrs(ifaddr);
    return false;
}

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

static char *cloudflare_api_request(const char *endpoint, const char *method, const char *data) {
    char url[512];
    snprintf(url, sizeof(url), "https://api.cloudflare.com/client/v4/zones/%s%s", cloudflare_config.zone_id, endpoint);
    char auth_header[512];
    snprintf(auth_header, sizeof(auth_header), "Authorization: Bearer %s", cloudflare_config.token);
    const char *headers[] = { auth_header, "Content-Type: application/json" };
    return http_request(url, method, headers, sizeof(headers) / sizeof(const char *), data);
}

// what Cloudflare said when it did not answer with a result: {"success":false,"errors":[{"code":...,"message":"..."}],"result":null}
static const char *cloudflare_error(json_object *response) {
    json_object *errors, *first, *message;
    if (json_object_object_get_ex(response, "errors", &errors) && json_object_is_type(errors, json_type_array) && json_object_array_length(errors) > 0 && (first = json_object_array_get_idx(errors, 0)) != NULL &&
        json_object_object_get_ex(first, "message", &message) && json_object_get_string(message) != NULL)
        return json_object_get_string(message);
    return "no result, and no error given";
}

static bool cloudflare_update(char *status_message, size_t status_size) {

    if (!cloudflare_config.enabled) {
        snprintf(status_message, status_size, "update disabled");
        return true;
    }

    char *zone_response = cloudflare_api_request("", "GET", NULL);
    if (!zone_response) {
        snprintf(status_message, status_size, "failed to fetch zone info");
        return false;
    }
    json_object *zone_json = json_tokener_parse(zone_response);
    if (!zone_json) {
        snprintf(status_message, status_size, "failed to parse zone response");
        free(zone_response);
        return false;
    }

    json_object *zone_result_obj, *zone_name_obj;
    const char *zone_name = (json_object_object_get_ex(zone_json, "result", &zone_result_obj) && json_object_object_get_ex(zone_result_obj, "name", &zone_name_obj)) ? json_object_get_string(zone_name_obj) : NULL;
    if (!zone_name) {
        snprintf(status_message, status_size, "could not get zone name (%s)", cloudflare_error(zone_json));
        json_object_put(zone_json);
        free(zone_response);
        return false;
    }

    char full_dns_name[256];
    if (strcmp(cloudflare_config.dns_name, "@") == 0)
        snprintf(full_dns_name, sizeof(full_dns_name), "%s", zone_name);
    else
        snprintf(full_dns_name, sizeof(full_dns_name), "%s.%s", cloudflare_config.dns_name, zone_name);

    json_object_put(zone_json);
    free(zone_response);

    char *records_response = cloudflare_api_request("/dns_records", "GET", NULL);
    if (!records_response) {
        snprintf(status_message, status_size, "failed to fetch DNS records");
        return false;
    }
    json_object *records_json = json_tokener_parse(records_response);
    if (!records_json) {
        snprintf(status_message, status_size, "failed to parse DNS records");
        free(records_response);
        return false;
    }

    const char *record_id = NULL, *record_ip = NULL;
    json_object *records_result;
    if (!json_object_object_get_ex(records_json, "result", &records_result) || !json_object_is_type(records_result, json_type_array)) {
        snprintf(status_message, status_size, "failed to read DNS records (%s)", cloudflare_error(records_json));
        json_object_put(records_json);
        free(records_response);
        return false;
    }
    for (size_t i = 0; i < json_object_array_length(records_result); i++) {
        json_object *record = json_object_array_get_idx(records_result, i);
        json_object *name_obj;
        if (json_object_object_get_ex(record, "name", &name_obj)) {
            const char *name = json_object_get_string(name_obj);
            if (name != NULL && strcmp(name, full_dns_name) == 0) {
                json_object *id_obj, *content_obj;
                if (json_object_object_get_ex(record, "id", &id_obj))
                    record_id = json_object_get_string(id_obj);
                if (json_object_object_get_ex(record, "content", &content_obj))
                    record_ip = json_object_get_string(content_obj);
                break;
            }
        }
    }
    if (!record_id || !record_ip) {
        snprintf(status_message, status_size, "no matching DNS record found for %s", full_dns_name);
        json_object_put(records_json);
        free(records_response);
        return false;
    }

    char public_ip[64];
    if (!get_public_ip(public_ip, sizeof(public_ip))) {
        snprintf(status_message, status_size, "failed to get current IP address");
        json_object_put(records_json);
        free(records_response);
        return false;
    }

    if (strcmp(public_ip, record_ip) == 0) {
        snprintf(status_message, status_size, "IP valid at %s", public_ip);
        json_object_put(records_json);
        free(records_response);
        return true;
    }

    json_object *update_json = json_object_new_object();
    json_object_object_add(update_json, "name", json_object_new_string(full_dns_name));
    json_object_object_add(update_json, "type", json_object_new_string("A"));
    json_object_object_add(update_json, "content", json_object_new_string(public_ip));
    json_object_object_add(update_json, "proxied", json_object_new_boolean(false));
    json_object_object_add(update_json, "ttl", json_object_new_int(600));

    char endpoint[256];
    snprintf(endpoint, sizeof(endpoint), "/dns_records/%s", record_id);

    bool success = false;
    const char *update_data = json_object_to_json_string(update_json);
    char *update_response = cloudflare_api_request(endpoint, "PUT", update_data);
    json_object_put(update_json);
    json_object_put(records_json);
    free(records_response);
    if (update_response) {
        json_object *update_result = json_tokener_parse(update_response);
        if (update_result) {
            json_object *success_obj;
            if (json_object_object_get_ex(update_result, "success", &success_obj))
                success = json_object_get_boolean(success_obj);
            json_object_put(update_result);
        }
        free(update_response);
    }
    snprintf(status_message, status_size, "IP update %s from %s to %s", success ? "succeeded" : "failed", record_ip, public_ip);

    return success;
}

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

#include <miniupnpc/miniupnpc.h>
#include <miniupnpc/upnpcommands.h>
#include <miniupnpc/upnperrors.h>

static bool upnp_update_single(const upnp_mapping_t *mapping, struct UPNPUrls *urls, struct IGDdatas *data, const char *local_ip, const char *externalIPAddress, char *status_message, size_t status_size) {

    char intClient[64] = "", intPort[16] = "", desc[256] = "", enabled[16] = "", duration[16] = "", extPort[16];
    snprintf(extPort, sizeof(extPort), "%d", mapping->port_external);

    char protocol_upper[16];
    strcpy(protocol_upper, mapping->protocol);
    for (char *p = protocol_upper; *p; p++)
        *p = (char)toupper(*p);

    int result = UPNP_GetSpecificPortMappingEntry(urls->controlURL, data->first.servicetype, extPort, protocol_upper, NULL, intClient, intPort, desc, enabled, duration);
    bool mapping_exists = (result == UPNPCOMMAND_SUCCESS);
    bool mapping_correct = false;
    if (mapping_exists)
        if (strcmp(intClient, local_ip) == 0 && atoi(intPort) == mapping->port_internal && strstr(desc, mapping->service) != NULL)
            mapping_correct = true;
    if (mapping_correct) {
        snprintf(status_message, status_size, "'%s' exists %s:%d->%s:%d %s", mapping->service, local_ip, mapping->port_internal, externalIPAddress, mapping->port_external, mapping->protocol);
        return true;
    }
    if (mapping_exists)
        if ((result = UPNP_DeletePortMapping(urls->controlURL, data->first.servicetype, extPort, protocol_upper, NULL)) != UPNPCOMMAND_SUCCESS)
            printf("warning: failed to remove old UPnP mapping: %s\n", strupnperror(result));

    char intPortStr[16];
    snprintf(intPortStr, sizeof(intPortStr), "%d", mapping->port_internal);

    result = UPNP_AddPortMapping(urls->controlURL, data->first.servicetype, extPort, intPortStr, local_ip, mapping->service, mapping->protocol, NULL, "0");
    if (result != UPNPCOMMAND_SUCCESS)
        result = UPNP_AddPortMapping(urls->controlURL, data->first.servicetype, extPort, intPortStr, local_ip, mapping->service, protocol_upper, NULL, "0");

    bool success = (result == UPNPCOMMAND_SUCCESS);
    snprintf(status_message, status_size, "'%s' creation %s %s:%d->%s:%d %s%s%s", mapping->service, success ? "succeeded" : "failed", local_ip, mapping->port_internal, externalIPAddress, mapping->port_external, mapping->protocol,
             success ? "" : ": ", success ? "" : strupnperror(result));

    return success;
}

static bool upnp_update(char *status_message, size_t status_size) {

    if (!upnp_config.enabled) {
        snprintf(status_message, status_size, "mapping disabled");
        return true;
    }

    if (upnp_config.count == 0) {
        snprintf(status_message, status_size, "no mappings configured");
        return true;
    }

    char local_ip[64];
    if (!get_local_ip(local_ip, sizeof(local_ip))) {
        snprintf(status_message, status_size, "failed to get local IP address");
        return false;
    }

    struct UPNPUrls urls;
    struct IGDdatas data;
    char lanaddr[64] = "";
    int error = 0;
    struct UPNPDev *devlist = upnpDiscover(2000, NULL, NULL, 0, 0, 2, &error);
    if (!devlist) {
        snprintf(status_message, status_size, "no UPnP devices found");
        return false;
    }
#if MINIUPNPC_API_VERSION < 18
    int result = UPNP_GetValidIGD(devlist, &urls, &data, lanaddr, sizeof(lanaddr));
#else
    int result = UPNP_GetValidIGD(devlist, &urls, &data, lanaddr, sizeof(lanaddr), NULL, 0);
#endif
    if (result != 1 && result != 2) {
        snprintf(status_message, status_size, "no valid UPnP IGD found");
        freeUPNPDevlist(devlist);
        return false;
    }

    char externalIPAddress[64] = "";
    UPNP_GetExternalIPAddress(urls.controlURL, data.first.servicetype, externalIPAddress);

    int success_count = 0;
    char overall_status[512] = "";
    int overall_offset = 0;

    for (int i = 0; i < upnp_config.count; i++) {
        char individual_status[256] = "";
        if (upnp_update_single(&upnp_config.mappings[i], &urls, &data, local_ip, externalIPAddress, individual_status, sizeof(individual_status)))
            success_count++;
        overall_offset += snprintf(&overall_status[overall_offset], sizeof(overall_status) - (size_t)overall_offset, "[%d]: %s, ", i + 1, individual_status);
    }
    if (overall_offset > 1)
        overall_status[overall_offset - 2] = '\0';

    FreeUPNPUrls(&urls);
    freeUPNPDevlist(devlist);

    snprintf(status_message, status_size, "%d/%d succeeded - %s", success_count, upnp_config.count, overall_status);

    return (success_count == upnp_config.count);
}

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

// the outcome as fields as well as text, so the latency can be mined without parsing the message:
// url, http_code and latency_ms (ms, to the microsecond) and bytes on a response, error without one
static bool check_connectivity(char *status_message, size_t status_size, json_object *fields) {
    char details[256];
    http_head_result_t result = { 0 };
    bool success = http_head(connectivity_config.url, details, sizeof(details), &result);
    snprintf(status_message, status_size, "connection to '%s' %s (%s)", connectivity_config.url, success ? "succeeded" : "failed", details);
    json_object_object_add(fields, "url", json_object_new_string(connectivity_config.url));
    if (success) {
        char ms[32];
        snprintf(ms, sizeof(ms), "%.3f", result.ms);
        json_object_object_add(fields, "http_code", json_object_new_int((int)result.code));
        json_object_object_add(fields, "latency_ms", json_object_new_double_s(result.ms, ms));
        json_object_object_add(fields, "bytes", json_object_new_int64(result.bytes));
    } else
        json_object_object_add(fields, "error", json_object_new_string(details));
    return success;
}

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

// bandwidth, against Cloudflare's speed test (<url>/__down?bytes=N, <url>/__up): latency at rest, then several connections at once
// for a set time each way (the first seconds not counted, while they speed up), probing latency all the while to see what the load
// does to it. Each answer says how long the server spent on it (Server-Timing), which is taken off its time to the first byte, so
// a latency is the network's part

typedef struct {
    double server_ms; // the server's own time on this answer
    char colo[16];    // the Cloudflare site that answered
} performance_headers_t;

typedef struct {
    CURL *curl;
    bool added;           // in the multi now
    curl_off_t remaining; // upload: still to give, of this request
    curl_off_t *bytes;    // the count for this way
} performance_stream_t;

typedef struct {
    double mbps;       // over the counted time, < 0 if none
    double latency_ms; // median under the load, < 0 if no probe came back
    curl_off_t bytes;  // all moved, the uncounted start included
    char error[128];   // the first failure, "" if none
} performance_direction_t;

static double monotonic_seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static int performance_compare(const void *a, const void *b) {
    const double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static double performance_median(double *samples, const int count) {
    qsort(samples, (size_t)count, sizeof(double), performance_compare);
    return (count % 2) ? samples[count / 2] : (samples[count / 2 - 1] + samples[count / 2]) / 2.0;
}

static void performance_error(char *error, const size_t error_size, const CURLcode res, const long code) {
    if (res != CURLE_OK)
        snprintf(error, error_size, "%s", curl_easy_strerror(res));
    else
        snprintf(error, error_size, "HTTP %ld", code);
}

static size_t performance_discard(char *data __attribute__((unused)), size_t size, size_t nmemb, void *userp __attribute__((unused))) {
    return size * nmemb;
}

static size_t performance_receive(char *data __attribute__((unused)), size_t size, size_t nmemb, void *userp) {
    performance_stream_t *stream = (performance_stream_t *)userp;
    *stream->bytes += (curl_off_t)(size * nmemb);
    return size * nmemb;
}

static size_t performance_send(char *buffer, size_t size, size_t nitems, void *userp) {
    performance_stream_t *stream = (performance_stream_t *)userp;
    size_t length = size * nitems;
    if ((curl_off_t)length > stream->remaining)
        length = (size_t)stream->remaining;
    memset(buffer, '0', length);
    stream->remaining -= (curl_off_t)length;
    *stream->bytes += (curl_off_t)length;
    return length;
}

// the server's time (the dur= of each Server-Timing entry), and the site (colo:)
static size_t performance_header(char *data, size_t size, size_t nitems, void *userp) {
    performance_headers_t *headers = (performance_headers_t *)userp;
    const size_t length = size * nitems;
    char line[512];
    const size_t n = (length < sizeof(line) - 1) ? length : sizeof(line) - 1;
    memcpy(line, data, n);
    line[n] = '\0';
    if (strncasecmp(line, "server-timing:", 14) == 0) {
        for (const char *dur = strstr(line, "dur="); dur != NULL; dur = strstr(dur + 4, "dur="))
            headers->server_ms += strtod(dur + 4, NULL);
    } else if (strncasecmp(line, "colo:", 5) == 0)
        sscanf(line + 5, " %15[A-Za-z0-9]", headers->colo);
    return length;
}

static CURL *performance_easy(const char *url) {
    CURL *curl = curl_easy_init();
    if (curl == NULL)
        return NULL;
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_1_1); // a connection each: under HTTP/2 they would share one
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "connmon");
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, performance_discard);
    return curl;
}

// a request for nothing, timed from sending it to the first byte back, less the server's time
static CURL *performance_probe(const char *url, performance_headers_t *headers) {
    CURL *curl = performance_easy(url);
    if (curl == NULL)
        return NULL;
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, performance_header);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, headers);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
    return curl;
}

static double performance_probe_ms(CURL *curl, const performance_headers_t *headers) {
    curl_off_t sent = 0, answered = 0;
    curl_easy_getinfo(curl, CURLINFO_PRETRANSFER_TIME_T, &sent);
    curl_easy_getinfo(curl, CURLINFO_STARTTRANSFER_TIME_T, &answered);
    const double ms = (double)(answered - sent) / 1000.0;
    return (ms > headers->server_ms) ? ms - headers->server_ms : ms;
}

// one after another on one connection, at rest; the count that came back
static int performance_idle(const char *url, double *samples, const int max, performance_headers_t *headers, char *error, const size_t error_size) {
    CURL *curl = performance_probe(url, headers);
    if (curl == NULL) {
        snprintf(error, error_size, "failed to initialize");
        return 0;
    }
    int count = 0;
    for (int i = 0; i < max && running; i++) {
        headers->server_ms = 0;
        const CURLcode res = curl_easy_perform(curl);
        long code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
        if (res != CURLE_OK || code != 200) {
            performance_error(error, error_size, res, code);
            break;
        }
        samples[count++] = performance_probe_ms(curl, headers);
    }
    curl_easy_cleanup(curl);
    return count;
}

// the streams, each a request after another until the time is up; a stream that fails stops, and the first failure is kept
static void performance_direction(const bool upload, performance_direction_t *result) {

    result->mbps = -1.0;
    result->latency_ms = -1.0;
    result->bytes = 0;
    result->error[0] = '\0';

    char url[512], url_probe[512];
    if (upload)
        snprintf(url, sizeof(url), "%s/__up", performance_config.url);
    else
        snprintf(url, sizeof(url), "%s/__down?bytes=%d", performance_config.url, PERFORMANCE_REQUEST_BYTES);
    snprintf(url_probe, sizeof(url_probe), "%s/__down?bytes=0", performance_config.url);

    CURLM *multi = curl_multi_init();
    if (multi == NULL) {
        snprintf(result->error, sizeof(result->error), "failed to initialize");
        return;
    }
    struct curl_slist *no_expect = curl_slist_append(NULL, "Expect:"); // send the body at once, not after a 100 Continue

    performance_stream_t streams[MAX_PERFORMANCE_STREAMS] = { 0 };
    int live = 0;
    for (int i = 0; i < performance_config.streams; i++) {
        performance_stream_t *stream = &streams[i];
        stream->bytes = &result->bytes;
        stream->remaining = PERFORMANCE_REQUEST_BYTES;
        if ((stream->curl = performance_easy(url)) == NULL)
            continue;
        if (upload) {
            curl_easy_setopt(stream->curl, CURLOPT_POST, 1L);
            curl_easy_setopt(stream->curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)PERFORMANCE_REQUEST_BYTES);
            curl_easy_setopt(stream->curl, CURLOPT_READFUNCTION, performance_send);
            curl_easy_setopt(stream->curl, CURLOPT_READDATA, stream);
            curl_easy_setopt(stream->curl, CURLOPT_HTTPHEADER, no_expect);
            curl_easy_setopt(stream->curl, CURLOPT_UPLOAD_BUFFERSIZE, 524288L);
        } else {
            curl_easy_setopt(stream->curl, CURLOPT_WRITEFUNCTION, performance_receive);
            curl_easy_setopt(stream->curl, CURLOPT_WRITEDATA, stream);
            curl_easy_setopt(stream->curl, CURLOPT_BUFFERSIZE, 262144L);
        }
        if ((stream->added = (curl_multi_add_handle(multi, stream->curl) == CURLM_OK)))
            live++;
    }

    performance_headers_t probe_headers = { 0 };
    CURL *probe = performance_probe(url_probe, &probe_headers);
    bool probe_added = false;
    double samples[PERFORMANCE_PROBES_MAX];
    int sampled = 0;

    const double begin = monotonic_seconds(), warm = begin + PERFORMANCE_WARMUP, finish = begin + performance_config.duration;
    double now = begin, warm_at = -1.0, probe_next = warm;
    curl_off_t warm_bytes = 0;

    for (;;) {
        int active;
        curl_multi_perform(multi, &active);
        CURLMsg *msg;
        int queued;
        while ((msg = curl_multi_info_read(multi, &queued)) != NULL) {
            if (msg->msg != CURLMSG_DONE)
                continue;
            CURL *easy = msg->easy_handle;
            const CURLcode res = msg->data.result;
            long code = 0;
            curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &code);
            curl_multi_remove_handle(multi, easy);
            if (easy == probe) {
                probe_added = false;
                if (res == CURLE_OK && code == 200 && sampled < PERFORMANCE_PROBES_MAX)
                    samples[sampled++] = performance_probe_ms(probe, &probe_headers);
                continue;
            }
            for (int i = 0; i < performance_config.streams; i++)
                if (streams[i].curl == easy) {
                    streams[i].added = false;
                    if (res == CURLE_OK && code == 200) {
                        streams[i].remaining = PERFORMANCE_REQUEST_BYTES;
                        streams[i].added = (curl_multi_add_handle(multi, easy) == CURLM_OK);
                    } else if (result->error[0] == '\0')
                        performance_error(result->error, sizeof(result->error), res, code);
                    if (!streams[i].added)
                        live--;
                    break;
                }
        }
        now = monotonic_seconds();
        if (warm_at < 0 && now >= warm) {
            warm_at = now;
            warm_bytes = result->bytes;
        }
        if (!running || live == 0 || now >= finish)
            break;
        if (probe != NULL && !probe_added && now >= probe_next) {
            probe_headers.server_ms = 0;
            probe_added = (curl_multi_add_handle(multi, probe) == CURLM_OK);
            probe_next = now + PERFORMANCE_PROBE_INTERVAL;
        }
        curl_multi_poll(multi, NULL, 0, 100, NULL);
    }

    if (warm_at >= 0 && now > warm_at)
        result->mbps = (double)(result->bytes - warm_bytes) * 8.0 / (now - warm_at) / 1e6;
    else if (result->error[0] == '\0')
        snprintf(result->error, sizeof(result->error), "nothing counted");
    if (sampled > 0)
        result->latency_ms = performance_median(samples, sampled);

    for (int i = 0; i < performance_config.streams; i++)
        if (streams[i].curl != NULL) {
            if (streams[i].added)
                curl_multi_remove_handle(multi, streams[i].curl);
            curl_easy_cleanup(streams[i].curl);
        }
    if (probe != NULL) {
        if (probe_added)
            curl_multi_remove_handle(multi, probe);
        curl_easy_cleanup(probe);
    }
    curl_multi_cleanup(multi);
    curl_slist_free_all(no_expect);
}

static void performance_add_double(json_object *fields, const char *key, const double value) {
    char text[32];
    snprintf(text, sizeof(text), "%.1f", value);
    json_object_object_add(fields, key, json_object_new_double_s(value, text));
}

static void performance_describe(char *text, const size_t text_size, const char *name, const performance_direction_t *direction) {
    char latency[48] = "";
    if (direction->latency_ms >= 0)
        snprintf(latency, sizeof(latency), " (latency %.1f ms)", direction->latency_ms);
    if (direction->mbps < 0)
        snprintf(text, text_size, "%s failed (%s)", name, direction->error);
    else if (direction->error[0] != '\0')
        snprintf(text, text_size, "%s %.1f Mbit/s%s, but failed (%s)", name, direction->mbps, latency, direction->error);
    else
        snprintf(text, text_size, "%s %.1f Mbit/s%s", name, direction->mbps, latency);
}

// url, colo, latency_ms and jitter_ms at rest; download_mbps, latency_down_ms and bytes_down, and the same for up; error on a failure
static bool check_performance(char *status_message, size_t status_size, json_object *fields) {

    json_object_object_add(fields, "url", json_object_new_string(performance_config.url));

    char url_probe[512];
    snprintf(url_probe, sizeof(url_probe), "%s/__down?bytes=0", performance_config.url);
    performance_headers_t headers = { 0 };
    double idle[PERFORMANCE_IDLE_SAMPLES];
    char error[128] = "";
    const int idled = performance_idle(url_probe, idle, PERFORMANCE_IDLE_SAMPLES, &headers, error, sizeof(error));
    if (idled == 0) {
        snprintf(status_message, status_size, "speed test to '%s' failed (%s)", performance_config.url, error);
        json_object_object_add(fields, "error", json_object_new_string(error));
        return false;
    }
    double jitter = 0.0;
    for (int i = 1; i < idled; i++)
        jitter += (idle[i] > idle[i - 1]) ? idle[i] - idle[i - 1] : idle[i - 1] - idle[i];
    if (idled > 1)
        jitter /= (idled - 1);
    const double latency = performance_median(idle, idled);

    performance_direction_t down, up;
    performance_direction(false, &down);
    performance_direction(true, &up);

    if (headers.colo[0] != '\0')
        json_object_object_add(fields, "colo", json_object_new_string(headers.colo));
    performance_add_double(fields, "latency_ms", latency);
    performance_add_double(fields, "jitter_ms", jitter);
    if (down.mbps >= 0)
        performance_add_double(fields, "download_mbps", down.mbps);
    if (down.latency_ms >= 0)
        performance_add_double(fields, "latency_down_ms", down.latency_ms);
    json_object_object_add(fields, "bytes_down", json_object_new_int64(down.bytes));
    if (up.mbps >= 0)
        performance_add_double(fields, "upload_mbps", up.mbps);
    if (up.latency_ms >= 0)
        performance_add_double(fields, "latency_up_ms", up.latency_ms);
    json_object_object_add(fields, "bytes_up", json_object_new_int64(up.bytes));

    const bool success = down.error[0] == '\0' && up.error[0] == '\0';
    if (!success) {
        char errors[sizeof(down.error) + sizeof(up.error) + 32];
        snprintf(errors, sizeof(errors), "%s%s%s%s%s", down.error[0] ? "download: " : "", down.error, down.error[0] && up.error[0] ? ", " : "", up.error[0] ? "upload: " : "", up.error);
        json_object_object_add(fields, "error", json_object_new_string(errors));
    }

    char down_text[160], up_text[160];
    performance_describe(down_text, sizeof(down_text), "download", &down);
    performance_describe(up_text, sizeof(up_text), "upload", &up);
    snprintf(status_message, status_size, "%s, %s, latency %.1f ms (jitter %.1f ms) at rest, via %s, %.0f MB", down_text, up_text, latency, jitter, headers.colo[0] ? headers.colo : "?", (double)(down.bytes + up.bytes) / 1e6);

    return success;
}

// a time of day is due from that minute until PERFORMANCE_WINDOW after it, once for the day it fell on - the local day, so a time in
// the hour that repeats when summer time ends runs once (and one in the hour skipped when it starts, not that day)
static long performance_last_day[MAX_PERFORMANCE_TIMES];

static bool performance_due(const time_t now) {
    struct tm tm;
    if (localtime_r(&now, &tm) == NULL || tm.tm_year + 1900 < 2024) // the clock is not set yet (no RTC, before NTP)
        return false;
    const long today = (long)((now + tm.tm_gmtoff) / 86400);
    const int minute = tm.tm_hour * 60 + tm.tm_min;
    bool due = false;
    for (int i = 0; i < performance_config.count; i++) {
        const int at = performance_config.times[i];
        const int after = ((minute - at + 1440) % 1440) * 60 + tm.tm_sec; // s since it last came round
        const long day = (minute >= at) ? today : today - 1;
        if (after < PERFORMANCE_WINDOW && performance_last_day[i] != day) {
            performance_last_day[i] = day;
            due = true;
        }
    }
    return due;
}

// "05:00,17:30" as minutes past midnight; what is not a time of day is said and left out
static int performance_parse_times(const char *list, int *times, const int max) {
    char copy[CONFIG_MAX_STRING + 1];
    snprintf(copy, sizeof(copy), "%s", list);
    int count = 0;
    char *save = NULL;
    for (char *item = strtok_r(copy, ",", &save); item != NULL; item = strtok_r(NULL, ",", &save)) {
        while (isspace((unsigned char)*item))
            item++;
        int hour, minute;
        char extra;
        if (sscanf(item, "%d:%d %c", &hour, &minute, &extra) != 2 || hour < 0 || hour > 23 || minute < 0 || minute > 59)
            fprintf(stderr, "performance: '%s' is not a time of day (HH:MM), ignored\n", item);
        else if (count == max)
            fprintf(stderr, "performance: more than %d times, '%s' ignored\n", max, item);
        else
            times[count++] = hour * 60 + minute;
    }
    return count;
}

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

static bool do_heartbeat(char *status_message, size_t status_size) {
    static unsigned long counter = 0;
    snprintf(status_message, status_size, "daemon active (%lu)", ++counter);
    return true;
}

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

// fields, if any, are added to the message (and released here)
static void publish_status(const char *event_type, bool success, const char *message, bool verbose, json_object *fields) {

    if (verbose)
        printf("%s: %s\n", event_type, message);

    if (mqtt_enabled) {

        char topic[256 + 64];
        snprintf(topic, sizeof(topic), "%s/%s", mqtt_topic_prefix, hostname);

        json_object *json = json_object_new_object();
        json_object_object_add(json, "timestamp", json_object_new_int64(time(NULL)));
        json_object_object_add(json, "hostname", json_object_new_string(hostname));
        json_object_object_add(json, "event", json_object_new_string(event_type));
        json_object_object_add(json, "success", json_object_new_boolean(success));
        json_object_object_add(json, "message", json_object_new_string(message));

        if (strcmp(event_type, "heartbeat") == 0) {
            json_object_object_add(json, "cloudflare_enabled", json_object_new_boolean(cloudflare_config.enabled));
            json_object_object_add(json, "upnp_enabled", json_object_new_boolean(upnp_config.enabled));
            json_object_object_add(json, "upnp_mappings", json_object_new_int(upnp_config.count));
        }
        if (fields != NULL) {
            json_object_object_foreach(fields, key, value) json_object_object_add(json, key, json_object_get(value));
        }

        const char *json_str = json_object_to_json_string(json);
        mqtt_send(topic, json_str, (int)strlen(json_str));
        // and under its own event, retained too: <prefix>/<host>/<event> always holds the latest of each kind (on the host's
        // own topic, the latest of any - mostly a heartbeat - so a subscriber arriving late would wait for the next probe)
        char topic_event[sizeof(topic) + 64];
        snprintf(topic_event, sizeof(topic_event), "%s/%s", topic, event_type);
        mqtt_send(topic_event, json_str, (int)strlen(json_str));

        json_object_put(json);
    }
    if (fields != NULL)
        json_object_put(fields);
}

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

void signal_handler(int sig __attribute__((unused))) {
    if (running)
        running = false;
}

void process_loop(void) {

    time_t last_cloudflare = 0, last_upnp = 0, last_connectivity = 0, last_heartbeat = 0;

    char status_message[512];

    while (running) {

        if (running && cloudflare_config.enabled && intervalable(timing_config.cloudflare_check_period, &last_cloudflare, true))
            publish_status("cloudflare", cloudflare_update(status_message, sizeof(status_message)), status_message, cloudflare_config.verbose, NULL);

        if (running && upnp_config.enabled && intervalable(timing_config.upnp_check_period, &last_upnp, true))
            publish_status("upnp", upnp_update(status_message, sizeof(status_message)), status_message, upnp_config.verbose, NULL);

        if (running && connectivity_config.enabled && intervalable(timing_config.connectivity_check_period, &last_connectivity, true)) {
            json_object *fields = json_object_new_object();
            publish_status("connectivity", check_connectivity(status_message, sizeof(status_message), fields), status_message, connectivity_config.verbose, fields);
        }

        if (running && performance_config.enabled && performance_due(time(NULL))) {
            json_object *fields = json_object_new_object();
            const bool success = check_performance(status_message, sizeof(status_message), fields);
            if (running)
                publish_status("performance", success, status_message, performance_config.verbose, fields);
            else { // cut short by a stop: not a result, so not published over the last one
                printf("performance: stopped before it finished\n");
                json_object_put(fields);
            }
        }

        if (running && intervalable(timing_config.heartbeat_period, &last_heartbeat, false))
            publish_status("heartbeat", do_heartbeat(status_message, sizeof(status_message)), status_message, heartbeat_config.verbose, NULL);

        sleep(1);
    }
}

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

bool config_load_upnp_mappings(void) {

    upnp_config.count = 0;

    const char *service = config_get_string("upnp-service", "");
    int port_external = config_get_integer("upnp-port-external", 0);
    int port_internal = config_get_integer("upnp-port-internal", 0);
    const char *protocol = config_get_string("upnp-protocol", "tcp");
    if (strlen(service) > 0 && port_external > 0 && port_internal > 0) {
        upnp_config.mappings[0].service = service;
        upnp_config.mappings[0].port_external = port_external;
        upnp_config.mappings[0].port_internal = port_internal;
        upnp_config.mappings[0].protocol = protocol;
        upnp_config.count = 1;
    }
    for (int i = 1; i <= MAX_UPNP_MAPPINGS; i++) {
        char key[64];
        snprintf(key, sizeof(key), "upnp-service[%d]", i);
        const char *idx_service = config_get_string(key, "");
        snprintf(key, sizeof(key), "upnp-port-external[%d]", i);
        int idx_port_external = config_get_integer(key, 0);
        snprintf(key, sizeof(key), "upnp-port-internal[%d]", i);
        int idx_port_internal = config_get_integer(key, 0);
        snprintf(key, sizeof(key), "upnp-protocol[%d]", i);
        const char *idx_protocol = config_get_string(key, "tcp");
        if (strlen(idx_service) > 0 && idx_port_external > 0 && idx_port_internal > 0) {
            if (upnp_config.count < MAX_UPNP_MAPPINGS) {
                upnp_config.mappings[upnp_config.count].service = idx_service;
                upnp_config.mappings[upnp_config.count].port_external = idx_port_external;
                upnp_config.mappings[upnp_config.count].port_internal = idx_port_internal;
                upnp_config.mappings[upnp_config.count].protocol = idx_protocol;
                upnp_config.count++;
            }
        } else if (strlen(idx_service) > 0 || idx_port_external > 0 || idx_port_internal > 0) {
            break;
        }
    }
    return upnp_config.count > 0;
}

bool config_load_settings(const int argc, const char *argv[]) {

    if (!config_load(CONFIG_FILE_DEFAULT, argc, argv, config_options))
        return false;

    timing_config.cloudflare_check_period = config_get_integer("cloudflare-check-period", CLOUDFLARE_CHECK_PERIOD_DEFAULT);
    timing_config.upnp_check_period = config_get_integer("upnp-check-period", UPNP_CHECK_PERIOD_DEFAULT);
    timing_config.connectivity_check_period = config_get_integer("connectivity-check-period", CONNECTIVITY_CHECK_PERIOD_DEFAULT);
    timing_config.heartbeat_period = config_get_integer("heartbeat-period", HEARTBEAT_PERIOD_DEFAULT);

    cloudflare_config.dns_name = config_get_string("cloudflare-dns-name", "");
    cloudflare_config.zone_id = config_get_string("cloudflare-zone-id", "");
    cloudflare_config.token = config_get_string("cloudflare-token", "");
    cloudflare_config.enabled = timing_config.cloudflare_check_period > 0 && (strlen(cloudflare_config.dns_name) > 0 && strlen(cloudflare_config.zone_id) > 0 && strlen(cloudflare_config.token) > 0);
    cloudflare_config.verbose = config_get_bool("cloudflare-verbose", true);
    if (cloudflare_config.enabled)
        printf("cloudflare: '%s' (%d, %s)\n", cloudflare_config.dns_name, timing_config.cloudflare_check_period, cloudflare_config.verbose ? "verbose" : "quiet");

    config_load_upnp_mappings();
    upnp_config.enabled = timing_config.upnp_check_period > 0 && (upnp_config.count > 0);
    upnp_config.verbose = config_get_bool("upnp-verbose", true);
    if (upnp_config.enabled)
        for (int i = 0; i < upnp_config.count; i++)
            printf("upnp: [%d] '%s' %d->%d %s (%d, %s)\n", i + 1, upnp_config.mappings[i].service, upnp_config.mappings[i].port_internal, upnp_config.mappings[i].port_external, upnp_config.mappings[i].protocol,
                   timing_config.upnp_check_period, upnp_config.verbose ? "verbose" : "quiet");

    connectivity_config.url = config_get_string("connectivity-url", "");
    connectivity_config.enabled = timing_config.connectivity_check_period > 0 && (strlen(connectivity_config.url) > 0);
    connectivity_config.verbose = config_get_bool("connectivity-verbose", true);
    if (connectivity_config.enabled)
        printf("connectivity: '%s' (%d, %s)\n", connectivity_config.url, timing_config.connectivity_check_period, connectivity_config.verbose ? "verbose" : "quiet");

    performance_config.count = performance_parse_times(config_get_string("performance-check-times", ""), performance_config.times, MAX_PERFORMANCE_TIMES);
    performance_config.url = config_get_string("performance-url", PERFORMANCE_URL_DEFAULT);
    performance_config.duration = config_get_integer("performance-duration", PERFORMANCE_DURATION_DEFAULT);
    if (performance_config.duration < PERFORMANCE_DURATION_MIN)
        performance_config.duration = PERFORMANCE_DURATION_MIN;
    if (performance_config.duration > PERFORMANCE_DURATION_MAX)
        performance_config.duration = PERFORMANCE_DURATION_MAX;
    performance_config.streams = config_get_integer("performance-streams", PERFORMANCE_STREAMS_DEFAULT);
    if (performance_config.streams < 1)
        performance_config.streams = 1;
    if (performance_config.streams > MAX_PERFORMANCE_STREAMS)
        performance_config.streams = MAX_PERFORMANCE_STREAMS;
    performance_config.enabled = performance_config.count > 0 && (strlen(performance_config.url) > 0);
    performance_config.verbose = config_get_bool("performance-verbose", true);
    if (performance_config.enabled) {
        printf("performance: '%s' at ", performance_config.url);
        for (int i = 0; i < performance_config.count; i++)
            printf("%s%02d:%02d", i ? "," : "", performance_config.times[i] / 60, performance_config.times[i] % 60);
        printf(" (%ds each way, %d streams, %s)\n", performance_config.duration, performance_config.streams, performance_config.verbose ? "verbose" : "quiet");
    }

    heartbeat_config.enabled = (timing_config.heartbeat_period > 0);
    heartbeat_config.verbose = config_get_bool("heartbeat-verbose", false);
    if (heartbeat_config.enabled)
        printf("heartbeat: (%d, %s)\n", timing_config.heartbeat_period, heartbeat_config.verbose ? "verbose" : "quiet");

    mqtt_config.server = config_get_string("mqtt-server", MQTT_SERVER_DEFAULT);
    mqtt_config.client = config_get_string("mqtt-client", MQTT_CLIENT_DEFAULT);
    mqtt_config.debug = false;
    mqtt_topic_prefix = config_get_string("mqtt-topic-prefix", MQTT_TOPIC_PREFIX_DEFAULT);
    mqtt_enabled = mqtt_config.server != NULL && (strlen(mqtt_config.server) > 0);

    if (gethostname(hostname, sizeof(hostname)) != 0)
        strcpy(hostname, "unknown");

    return true;
}

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------

int main(int argc, const char **argv) {

    setbuf(stdout, NULL);

    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    if (!config_load_settings(argc, argv)) {
        fprintf(stderr, "failed to load configuration\n");
        return EXIT_FAILURE;
    }
    if (!cloudflare_config.enabled && !upnp_config.enabled && !connectivity_config.enabled && !performance_config.enabled) {
        fprintf(stderr, "Cloudflare, UPnP, connectivity and performance are all disabled, nothing to do\n");
        return EXIT_FAILURE;
    }

    if (mqtt_enabled && !mqtt_begin(&mqtt_config)) {
        fprintf(stderr, "failed to initialize MQTT\n");
        return EXIT_FAILURE;
    }

    http_begin();
    publish_status("startup", true, "daemon started", true, NULL);
    process_loop();
    publish_status("shutdown", true, "daemon stopped", true, NULL);
    http_end();

    if (mqtt_enabled)
        mqtt_end();

    return EXIT_SUCCESS;
}

// -----------------------------------------------------------------------------------------------------------------------------------------
// -----------------------------------------------------------------------------------------------------------------------------------------
