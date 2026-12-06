#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <curl/curl.h>
#include <errno.h>
#include <event2/buffer.h>
#include <event2/event.h>
#include <event2/http.h>
#include <json-c/json.h>
#include <libxml/parser.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include "wemo_dashboard.inc"

#define SERVICE "urn:Belkin:service:basicevent:1"
#define LIMIT 64
#define MAX_RESPONSE (256 * 1024)

struct device {
    char id[160], name[256], ip[INET_ADDRSTRLEN], control[512];
    bool dimmer;
};

struct endpoint {
    char ip[INET_ADDRSTRLEN];
    unsigned port;
};

struct dashboard {
    struct device devices[LIMIT];
    size_t count;
    struct endpoint configured[LIMIT];
    size_t configured_count;
    struct in_addr bind_address;
    unsigned port;
};

static size_t receive(char *data, size_t size, size_t count, void *context)
{
    struct evbuffer *buffer = context;
    size_t bytes = size * count;
    if (bytes > MAX_RESPONSE - evbuffer_get_length(buffer))
        return 0;
    return evbuffer_add(buffer, data, bytes) == 0 ? bytes : 0;
}

static xmlDocPtr fetch_xml(const char *url, const char *action, const char *args)
{
    CURL *curl = curl_easy_init();
    struct evbuffer *buffer = evbuffer_new();
    struct curl_slist *headers = NULL;
    xmlDocPtr doc = NULL;
    long status = 0;
    char soap[1024], header[160];

    if (!curl || !buffer)
        goto cleanup;
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http");
    curl_easy_setopt(curl, CURLOPT_PROXY, "");
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 2000L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, receive);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, buffer);
    if (action) {
        snprintf(header, sizeof(header), "SOAPACTION: \"" SERVICE "#%s\"", action);
        headers = curl_slist_append(NULL, header);
        if (!headers)
            goto cleanup;
        struct curl_slist *updated = curl_slist_append(headers, "Content-Type: text/xml");
        if (!updated)
            goto cleanup;
        headers = updated;
        snprintf(soap, sizeof(soap),
                 "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                 "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
                 "<s:Body><u:%s xmlns:u=\"" SERVICE "\">%s</u:%s></s:Body></s:Envelope>",
                 action, args, action);
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, soap);
    }
    if (curl_easy_perform(curl) == CURLE_OK &&
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status) == CURLE_OK &&
        status == 200 && evbuffer_get_length(buffer) > 0) {
        size_t length = evbuffer_get_length(buffer);
        const unsigned char *data = evbuffer_pullup(buffer, -1);
        if (data)
            doc = xmlReadMemory((const char *)data, (int)length, NULL, NULL,
                                XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING);
        if (doc && (doc->intSubset || doc->extSubset)) {
            xmlFreeDoc(doc);
            doc = NULL;
        }
    }

cleanup:
    curl_slist_free_all(headers);
    if (curl)
        curl_easy_cleanup(curl);
    if (buffer)
        evbuffer_free(buffer);
    return doc;
}

static xmlNodePtr child(xmlNodePtr node, const char *name)
{
    for (xmlNodePtr entry = node ? node->children : NULL; entry; entry = entry->next)
        if (entry->type == XML_ELEMENT_NODE && xmlStrEqual(entry->name, BAD_CAST name))
            return entry;
    return NULL;
}

static bool read_text(xmlNodePtr node, const char *tag, char *out, size_t size)
{
    xmlNodePtr entry = child(node, tag);
    xmlChar *value = entry ? xmlNodeGetContent(entry) : NULL;
    bool valid = value && *value && strlen((const char *)value) < size;
    if (valid)
        strcpy(out, (const char *)value);
    xmlFree(value);
    return valid;
}

static void add_device(struct dashboard *dashboard, const char *url,
                       const char *ip, unsigned port)
{
    xmlDocPtr doc = fetch_xml(url, NULL, NULL);
    if (!doc)
        return;

    struct device device = {0};
    char type[128], service_type[128], path[256];
    xmlNodePtr info = child(xmlDocGetRootElement(doc), "device");
    if (!read_text(info, "deviceType", type, sizeof(type)) ||
        !read_text(info, "UDN", device.id, sizeof(device.id)) ||
        !read_text(info, "friendlyName", device.name, sizeof(device.name)))
        goto cleanup;
    device.dimmer = strcmp(type, "urn:Belkin:device:dimmer:1") == 0;
    if (!device.dimmer && strcmp(type, "urn:Belkin:device:lightswitch:1") != 0 &&
        strcmp(type, "urn:Belkin:device:controllee:1") != 0 &&
        strcmp(type, "urn:Belkin:device:insight:1") != 0)
        goto cleanup;

    xmlNodePtr services = child(info, "serviceList");
    for (xmlNodePtr node = services ? services->children : NULL; node; node = node->next) {
        if (!read_text(node, "serviceType", service_type, sizeof(service_type)) ||
            strcmp(service_type, SERVICE) != 0 ||
            !read_text(node, "controlURL", path, sizeof(path)) ||
            path[0] != '/' || path[1] == '/')
            continue;
        snprintf(device.control, sizeof(device.control), "http://%.15s:%u%s", ip, port, path);
        strcpy(device.ip, ip);
        size_t i = 0;
        while (i < dashboard->count && strcmp(dashboard->devices[i].id, device.id) != 0)
            ++i;
        if (i < LIMIT) {
            dashboard->devices[i] = device;
            if (i == dashboard->count)
                ++dashboard->count;
        }
        break;
    }
cleanup:
    xmlFreeDoc(doc);
}

static long long milliseconds(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static int compare_devices(const void *left, const void *right)
{
    const struct device *a = left, *b = right;
    return strcasecmp(a->name, b->name);
}

static bool discover(struct dashboard *dashboard)
{
    static const char search[] = "M-SEARCH * HTTP/1.1\r\n"
        "HOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\n"
        "MX: 1\r\nST: " SERVICE "\r\n\r\n";
    struct sockaddr_in group = {.sin_family = AF_INET, .sin_port = htons(1900)};
    struct endpoint endpoints[LIMIT];
    size_t count = dashboard->configured_count;
    memcpy(endpoints, dashboard->configured, count * sizeof(endpoints[0]));
    bool search_sent = false;
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0)
        goto load_endpoints;
    if (dashboard->bind_address.s_addr != INADDR_ANY &&
        dashboard->bind_address.s_addr != htonl(INADDR_LOOPBACK) &&
        setsockopt(sock, IPPROTO_IP, IP_MULTICAST_IF,
                   &dashboard->bind_address, sizeof(dashboard->bind_address)) != 0) {
        close(sock);
        goto load_endpoints;
    }
    inet_pton(AF_INET, "239.255.255.250", &group.sin_addr);
    if (sendto(sock, search, sizeof(search) - 1, 0,
               (struct sockaddr *)&group, sizeof(group)) < 0) {
        close(sock);
        goto load_endpoints;
    }
    search_sent = true;

    long long deadline = milliseconds() + 5000;
    struct pollfd pending = {.fd = sock, .events = POLLIN};
    for (long long remaining; (remaining = deadline - milliseconds()) > 0 && count < LIMIT;) {
        int ready = poll(&pending, 1, remaining < 1000 ? (int)remaining : 1000);
        if (ready < 0)
            break;
        if (!ready) {
            if (milliseconds() < deadline)
                sendto(sock, search, sizeof(search) - 1, 0,
                       (struct sockaddr *)&group, sizeof(group));
            continue;
        }
        struct sockaddr_in sender;
        socklen_t sender_size = sizeof(sender);
        char packet[4096], ip[INET_ADDRSTRLEN];
        ssize_t size = recvfrom(sock, packet, sizeof(packet) - 1, 0,
                                (struct sockaddr *)&sender, &sender_size);
        if (size <= 0 || !inet_ntop(AF_INET, &sender.sin_addr, ip, sizeof(ip)))
            continue;
        packet[size] = '\0';
        char *save;
        for (char *line = strtok_r(packet, "\r\n", &save); line;
             line = strtok_r(NULL, "\r\n", &save)) {
            if (strncasecmp(line, "location:", 9) != 0)
                continue;
            char address[INET_ADDRSTRLEN];
            unsigned port;
            int end = 0;
            if (sscanf(line + 9, " http://%15[0-9.]:%5u/setup.xml%n",
                       address, &port, &end) != 2 || !end || line[9 + end] ||
                strcmp(ip, address) != 0 || port == 0 || port > 65535)
                break;
            size_t i = 0;
            while (i < count && (endpoints[i].port != port || strcmp(endpoints[i].ip, ip)))
                ++i;
            if (i == count) {
                strcpy(endpoints[count].ip, ip);
                endpoints[count++].port = port;
            }
            break;
        }
    }
    close(sock);

load_endpoints:
    dashboard->count = 0;
    for (size_t i = 0; i < count; ++i) {
        char url[64];
        snprintf(url, sizeof(url), "http://%.15s:%u/setup.xml", endpoints[i].ip, endpoints[i].port);
        add_device(dashboard, url, endpoints[i].ip, endpoints[i].port);
    }
    qsort(dashboard->devices, dashboard->count, sizeof(dashboard->devices[0]), compare_devices);
    return search_sent || dashboard->configured_count > 0;
}

static struct json_object *state(const struct device *device)
{
    struct json_object *result = json_object_new_object();
    json_object_object_add(result, "id", json_object_new_string(device->id));
    json_object_object_add(result, "name", json_object_new_string(device->name));
    json_object_object_add(result, "address", json_object_new_string(device->ip));
    json_object_object_add(result, "dimmer", json_object_new_boolean(device->dimmer));

    xmlDocPtr doc = fetch_xml(device->control, "GetBinaryState", "");
    xmlNodePtr response = doc ? child(child(xmlDocGetRootElement(doc), "Body"),
                                     "GetBinaryStateResponse") : NULL;
    char power[256], brightness[32];
    bool valid = read_text(response, "BinaryState", power, sizeof(power)) &&
                 (power[0] == '0' || power[0] == '1' || power[0] == '8');
    int level = 0;
    if (device->dimmer && read_text(response, "brightness", brightness, sizeof(brightness)))
        level = atoi(brightness);
    json_object_object_add(result, "on", valid ? json_object_new_boolean(power[0] != '0') : NULL);
    json_object_object_add(result, "brightness",
                           valid && device->dimmer ? json_object_new_int(level) : NULL);
    json_object_object_add(result, "error",
                           valid ? NULL : json_object_new_string("Could not read device state"));
    if (doc)
        xmlFreeDoc(doc);
    return result;
}

static void reply(struct evhttp_request *request, int status, const char *type,
                  const void *data, size_t size)
{
    struct evbuffer *body = evbuffer_new();
    if (!body || evbuffer_add(body, data, size) != 0) {
        if (body)
            evbuffer_free(body);
        evhttp_send_error(request, 500, NULL);
        return;
    }
    struct evkeyvalq *headers = evhttp_request_get_output_headers(request);
    evhttp_add_header(headers, "Content-Type", type);
    evhttp_add_header(headers, "Cache-Control", "no-store");
    evhttp_send_reply(request, status, NULL, body);
    evbuffer_free(body);
}

static void reply_json(struct evhttp_request *request, int status, struct json_object *value)
{
    const char *data = json_object_to_json_string_ext(value, JSON_C_TO_STRING_PLAIN);
    reply(request, status, "application/json", data, strlen(data));
    json_object_put(value);
}

static void error(struct evhttp_request *request, int status, const char *message)
{
    struct json_object *value = json_object_new_object();
    json_object_object_add(value, "error", json_object_new_string(message));
    reply_json(request, status, value);
}

static void list_devices(struct evhttp_request *request, const struct dashboard *dashboard)
{
    struct json_object *array = json_object_new_array();
    for (size_t i = 0; i < dashboard->count; ++i)
        json_object_array_add(array, state(&dashboard->devices[i]));
    reply_json(request, 200, array);
}

static void control(struct evhttp_request *request, const struct dashboard *dashboard,
                    struct json_object *data)
{
    struct json_object *id, *on, *brightness;
    if (!json_object_object_get_ex(data, "id", &id) ||
        !json_object_is_type(id, json_type_string)) {
        error(request, 400, "Expected a device ID");
        return;
    }
    const char *key = json_object_get_string(id);
    const struct device *device = NULL;
    for (size_t i = 0; i < dashboard->count; ++i) {
        if (strcmp(key, dashboard->devices[i].id) == 0) {
            device = &dashboard->devices[i];
            break;
        }
    }
    if (!device) {
        error(request, 404, "Device not found. Run discovery again.");
        return;
    }

    bool has_on = json_object_object_get_ex(data, "on", &on);
    bool has_brightness = json_object_object_get_ex(data, "brightness", &brightness);
    char args[100];
    if (has_on && !has_brightness && json_object_is_type(on, json_type_boolean)) {
        snprintf(args, sizeof(args), "<BinaryState>%d</BinaryState>", json_object_get_boolean(on));
    } else if (!has_on && has_brightness && device->dimmer &&
               json_object_is_type(brightness, json_type_int) &&
               json_object_get_int64(brightness) >= 1 && json_object_get_int64(brightness) <= 100) {
        snprintf(args, sizeof(args), "<BinaryState>1</BinaryState><brightness>%d</brightness>",
                 json_object_get_int(brightness));
    } else {
        error(request, 400, "Invalid device control");
        return;
    }
    xmlDocPtr doc = fetch_xml(device->control, "SetBinaryState", args);
    xmlNodePtr response = doc ? child(child(xmlDocGetRootElement(doc), "Body"),
                                     "SetBinaryStateResponse") : NULL;
    bool success = response != NULL;
    if (doc)
        xmlFreeDoc(doc);
    if (success)
        reply_json(request, 200, state(device));
    else
        error(request, 502, "Device did not confirm the command. Refresh its state.");
}

static void handle(struct evhttp_request *request, void *context)
{
    struct dashboard *dashboard = context;
    const struct evkeyvalq *headers = evhttp_request_get_input_headers(request);
    const char *host = evhttp_find_header(headers, "Host");
    const char *path = evhttp_request_get_uri(request);
    enum evhttp_cmd_type method = evhttp_request_get_command(request);
    if (method == EVHTTP_REQ_GET && strcmp(path, "/") == 0) {
        reply(request, 200, "text/html; charset=utf-8",
              wemo_dashboard_html, wemo_dashboard_html_len);
        return;
    }
    if (method == EVHTTP_REQ_GET && strcmp(path, "/api/devices") == 0) {
        list_devices(request, dashboard);
        return;
    }
    if (method != EVHTTP_REQ_POST ||
        (strcmp(path, "/api/discover") && strcmp(path, "/api/control"))) {
        error(request, 404, "Page not found");
        return;
    }
    const char *type = evhttp_find_header(headers, "Content-Type");
    const char *origin = evhttp_find_header(headers, "Origin");
    static const char scheme[] = "http://";
    if (origin && (!host || strncmp(origin, scheme, sizeof(scheme) - 1) != 0 ||
                   strcasecmp(origin + sizeof(scheme) - 1, host) != 0)) {
        error(request, 403, "Invalid origin");
        return;
    }
    if (!type || strcasecmp(type, "application/json")) {
        error(request, 415, "Expected JSON");
        return;
    }

    struct evbuffer *body = evhttp_request_get_input_buffer(request);
    size_t length = evbuffer_get_length(body);
    char input[4097];
    if (!length || length >= sizeof(input) ||
        evbuffer_copyout(body, input, length) != (ssize_t)length) {
        error(request, 400, "Invalid request body");
        return;
    }
    input[length] = '\0';
    struct json_tokener *parser = json_tokener_new();
    json_tokener_set_flags(parser, JSON_TOKENER_STRICT | JSON_TOKENER_VALIDATE_UTF8);
    struct json_object *data = json_tokener_parse_ex(parser, input, (int)length + 1);
    bool valid = json_tokener_get_error(parser) == json_tokener_success &&
                 json_tokener_get_parse_end(parser) == length &&
                 json_object_is_type(data, json_type_object);
    json_tokener_free(parser);
    if (!valid)
        error(request, 400, "Invalid JSON object");
    else if (strcmp(path, "/api/control") == 0)
        control(request, dashboard, data);
    else if (discover(dashboard))
        list_devices(request, dashboard);
    else
        error(request, 502, "Could not start discovery");
    json_object_put(data);
}

static bool configure_endpoint(struct dashboard *dashboard, const char *value)
{
    struct endpoint endpoint;
    struct in_addr address;
    int end = 0;
    if (sscanf(value, "%15[0-9.]:%5u%n", endpoint.ip, &endpoint.port, &end) != 2 ||
        !end || value[end] || !endpoint.port || endpoint.port > 65535 ||
        inet_pton(AF_INET, endpoint.ip, &address) != 1)
        return false;
    for (size_t i = 0; i < dashboard->configured_count; ++i) {
        const struct endpoint *configured = &dashboard->configured[i];
        if (configured->port == endpoint.port && strcmp(configured->ip, endpoint.ip) == 0)
            return true;
    }
    if (dashboard->configured_count == LIMIT)
        return false;
    dashboard->configured[dashboard->configured_count++] = endpoint;
    return true;
}

static bool load_configuration(struct dashboard *dashboard)
{
    const char *path = "wemo-devices.conf";
    FILE *file = fopen(path, "r");
    if (!file) {
        if (errno == ENOENT)
            return true;
        perror(path);
        return false;
    }
    char *line = NULL;
    size_t capacity = 0, number = 0;
    bool valid = true;
    while (getline(&line, &capacity, file) >= 0) {
        ++number;
        char *value = line + strspn(line, " \t");
        value[strcspn(value, "\r\n")] = '\0';
        if (*value && *value != '#' && !configure_endpoint(dashboard, value)) {
            fprintf(stderr, "%s:%zu: expected a valid IPv4-address:port\n", path, number);
            valid = false;
            break;
        }
    }
    if (ferror(file)) {
        perror(path);
        valid = false;
    }
    free(line);
    fclose(file);
    return valid;
}

int main(int argc, char **argv)
{
    struct dashboard dashboard = {.port = 8766};
    const char *bind = "0.0.0.0";
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--bind") == 0 && i + 1 < argc) {
            bind = argv[++i];
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            char *end;
            unsigned long port = strtoul(argv[++i], &end, 10);
            if (*end || !port || port > 65535)
                goto usage;
            dashboard.port = (unsigned)port;
        } else if (strcmp(argv[i], "--device") == 0 && i + 1 < argc) {
            if (!configure_endpoint(&dashboard, argv[++i]))
                goto usage;
        } else {
            goto usage;
        }
    }
    if (inet_pton(AF_INET, bind, &dashboard.bind_address) != 1)
        goto usage;
    if (!load_configuration(&dashboard))
        return EXIT_FAILURE;

    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
        return EXIT_FAILURE;
    struct event_base *base = event_base_new();
    struct evhttp *http = base ? evhttp_new(base) : NULL;
    int result = EXIT_FAILURE;
    if (!http || evhttp_bind_socket(http, bind, (unsigned short)dashboard.port) != 0) {
        fprintf(stderr, "Could not listen on %s:%u\n", bind, dashboard.port);
        goto cleanup;
    }
    evhttp_set_gencb(http, handle, &dashboard);
    evhttp_set_max_body_size(http, 4096);
    evhttp_set_max_headers_size(http, 8192);
    evhttp_set_timeout(http, 10);

    puts("Discovering WeMo devices…");
    if (!discover(&dashboard))
        fprintf(stderr, "Startup discovery failed. Retry from the dashboard.\n");
    printf("Found %zu devices. Open http://%s:%u/\n", dashboard.count,
           dashboard.bind_address.s_addr == INADDR_ANY ? "127.0.0.1" : bind,
           dashboard.port);
    fflush(stdout);
    result = event_base_dispatch(base) < 0 ? EXIT_FAILURE : EXIT_SUCCESS;
cleanup:
    if (http)
        evhttp_free(http);
    if (base)
        event_base_free(base);
    curl_global_cleanup();
    return result;

usage:
    fprintf(stderr, "Usage: %s [--bind IPv4-address] [--port 1-65535] [--device IPv4-address:port]...\n", argv[0]);
    return EXIT_FAILURE;
}
