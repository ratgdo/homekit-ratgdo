/****************************************************************************
 * RATGDO HomeKit
 * https://ratcloud.llc
 * https://github.com/PaulWieland/ratgdo
 *
 * Copyright (c) 2023-26 David A Kerr... https://github.com/dkerr64/
 * All Rights Reserved.
 * Licensed under terms of the GPL-3.0 License.
 *
 * Contributions acknowledged from
 * Brandon Matthews... https://github.com/thenewwazoo
 * Jonathan Stroud...  https://github.com/jgstroud
 * Mitchell Solomon... https://github.com/mitchjs
 *
 */

// C/C++ language includes
#include <string>
#include <tuple>
#include <unordered_map>
#include <time.h>
#ifndef ESP8266
#include <atomic>
#endif
#include <algorithm>

// ESP system includes
#include <Ticker.h>
#include <MD5Builder.h>
#include <StreamString.h>
#ifdef ESP8266
#include <arduino_homekit_server.h>
#include <eboot_command.h>
#include <ESP8266mDNS.h>
#else
#include "esp_core_dump.h"
#include <ESPmDNS.h>
#include <lwip/sockets.h>
// Preserve Arduino's IPAddress constant rather than lwIP's integer macro.
#undef INADDR_NONE
#endif

// RATGDO project includes
#ifdef USE_GDOLIB
#include "gdo.h"
#endif
#include "ratgdo.h"
#include "config.h"
#include "comms.h"
#include "web.h"
#include "homekit.h"
#include "softAP.h"
#include "json.h"
#include "led.h"
#ifdef ESP8266
#include "wifi_8266.h"
#endif
#ifdef RATGDO32_DISCO
#include "vehicle.h"
#endif
#include "encoder.h"

// built by "build_web_content.py"
#include "webcontent.h"

// Logger tag
static const char *TAG = "ratgdo-http";

// Browser cache control, time in seconds after which browser cache invalid
// This is used for CSS, JS and IMAGE file types.  Set to 30 days !!
#define CACHE_CONTROL (60 * 60 * 24 * 30)

// Forward declare the internal URI handling functions...
void handle_reset();
void handle_status();
void handle_everything();
void handle_setgdo();
void handle_logout();
void handle_auth();
void handle_subscribe();
void handle_showlog();
void handle_showrebootlog();
void handle_crashlog();
void handle_clearcrashlog();
void handle_healthcheck();
#ifdef CRASH_DEBUG
void handle_forcecrash();
void handle_crash_oom();
void *crashptr;
char *test_str = NULL;
#endif
void handle_update();
void handle_firmware_upload();
void SSEHandler(uint32_t channel);
static void sendSSEHeartbeats();
void add_static_mdns();
void add_dynamic_mdns();

// Built in URI handlers
const char restEvents[] = "/rest/events/";
using HandlerPair = std::pair<HTTPMethod, void (*)()>;
using RouteEntry = std::pair<std::string_view, HandlerPair>;

constexpr std::array builtInUri = {
    RouteEntry{"/status.json", {HTTP_GET, handle_status}},
    RouteEntry{"/reset", {HTTP_POST, handle_reset}},
    RouteEntry{"/reboot", {HTTP_POST, handle_reboot}},
    RouteEntry{"/setgdo", {HTTP_POST, handle_setgdo}},
    RouteEntry{"/logout", {HTTP_GET, handle_logout}},
    RouteEntry{"/auth", {HTTP_GET, handle_auth}},
    RouteEntry{"/showlog", {HTTP_GET, handle_showlog}},
    RouteEntry{"/showrebootlog", {HTTP_GET, handle_showrebootlog}},
    RouteEntry{"/wifiap", {HTTP_POST, handle_wifiap}},
    RouteEntry{"/wifinets", {HTTP_GET, handle_wifinets}},
    RouteEntry{"/setssid", {HTTP_POST, handle_setssid}},
    RouteEntry{"/rescan", {HTTP_POST, handle_rescan}},
    RouteEntry{"/crashlog", {HTTP_GET, handle_crashlog}},
    RouteEntry{"/clearcrashlog", {HTTP_GET, handle_clearcrashlog}},
    RouteEntry{"/healthcheck", {HTTP_GET, handle_healthcheck}},
#ifdef CRASH_DEBUG
    RouteEntry{"/forcecrash", {HTTP_POST, handle_forcecrash}},
    RouteEntry{"/crashoom", {HTTP_POST, handle_crash_oom}},
#endif
    RouteEntry{"/rest/events/subscribe", {HTTP_GET, handle_subscribe}}};

constexpr const HandlerPair *find_builtInHandler(std::string_view target_uri)
{
    for (const auto &entry : builtInUri)
    {
        if (entry.first == target_uri)
            return &entry.second;
    }
    return nullptr;
}

// Message returned for protected status fields when not authentication and it is required.
constexpr const char authRequired[] = "Auth required";
bool protectSensitive = false;

// Declare web server on HTTP port 80.
#ifdef ESP8266
ESP8266WebServer server(80);
#else
WebServer server(80);
#endif

// Local copy of door status
GarageDoor last_reported_garage_door;
bool last_reported_paired = false;
#ifdef RATGDO32_DISCO
bool last_reported_assist_laser = false;
#endif
_millis_t lastDoorUpdateAt;
_millis_t lastDoorOpenAt;
_millis_t lastDoorCloseAt;
GarageDoorCurrentState lastDoorState = (GarageDoorCurrentState)0xff;
static bool new_ipv4_address = false;
static bool new_ipv6_address = false;

bool web_setup_done = false;

// Implement our own firmware update so can enforce MD5 check.
// Based on ESP8266HTTPUpdateServer
std::string _updaterError;
bool _authenticatedUpdate;
char firmwareMD5[36] = "";
size_t firmwareSize = 0;

// OTA tears down UART/GDO services. Recover by a clean restart rather than
// rebuilding drivers/queues from an HTTP callback or remaining offline if the
// uploader disappears before requesting its normal reboot.
static bool otaServicesStopped = false;
static bool otaUploadActive = false;
static bool otaRecoveryPending = false;
static _millis_t otaRecoveryStart = 0;
static uint32_t otaRecoveryDelay = 0;
static constexpr uint32_t OTA_FAILURE_RESTART_MS = 1000;
static constexpr uint32_t OTA_STAGED_RESTART_MS = 30000;

static bool recoverStoppedOTAServices()
{
    if (!otaRecoveryPending || otaUploadActive)
        return false;
    if (_millis() - otaRecoveryStart < otaRecoveryDelay)
        return false;
    otaRecoveryPending = false;
    ESP_LOGW(TAG, "Restarting to restore services stopped for firmware upload");
    server.stop();
    sync_and_restart();
    return true;
}

// Common HTTP responses
constexpr char response400missing[] = "400: Bad Request, missing argument\n";
constexpr char response400invalid[] = "400: Bad Request, invalid argument\n";
constexpr char response404[] = "404: Not Found\n";
constexpr char response503[] = "503: Service Unavailable.\n";
constexpr char response200[] = "HTTP/1.1 200 OK\nContent-Type: text/plain\nConnection: close\n\n";

const char *http_methods[] = {"HTTP_ANY", "HTTP_GET", "HTTP_HEAD", "HTTP_POST", "HTTP_PUT", "HTTP_PATCH", "HTTP_DELETE", "HTTP_OPTIONS"};

// All this is to support a 303 redirect to js.map files when debugging, so we don't have to embed in our firmware !!!!
#ifndef STRINGIFY
#define STRINGIFY_HELPER(x) #x
#define STRINGIFY(x) STRINGIFY_HELPER(x)
#endif
// If not building in main github repo, then add -D GITUSER=your_userid to the compile line (no quotes, STRINGIFY adds that here)
#ifndef GITUSER
#define _GITUSER "ratgdo"
#else
#define _GITUSER STRINGIFY(GITUSER)
#endif
#ifndef GITREPO
#ifdef ESP8266
#define _GITREPO "homekit-ratgdo"
#else
#define _GITREPO "homekit-ratgdo32"
#endif
#else
#define _GITREPO STRINGIFY(GITREPO)
#endif
#ifndef GITBRANCH
#define _GITBRANCH "main"
#else
#define _GITBRANCH STRINGIFY(GITBRANCH)
#endif
constexpr char gitUser[] = _GITUSER;
constexpr char gitRepo[] = _GITREPO;
constexpr char gitRawURL[] = "https://raw.githubusercontent.com/" _GITUSER "/" _GITREPO "/refs/heads/" _GITBRANCH;
constexpr char gitTaggedURL[] = "https://raw.githubusercontent.com/" _GITUSER "/" _GITREPO "/refs/tags/v" AUTO_VERSION;

// For Server Sent Events (SSE) support
// Just reloading page causes register on new channel.  So we need a reasonable number
// to accommodate "extra" until old one is detected as disconnected.
#define SSE_MAX_CHANNELS 8
struct SSESubscription
{
    IPAddress clientIP;
    WiFiClient client;
    Ticker heartbeatTimer;
    uint32_t heartbeatInterval;
    bool SSEconnected;
    int SSEfailCount;
    String clientUUID;
    bool logViewer;
    // Set by heartbeatTimer, sent from the main loop by sendSSEHeartbeats().
#ifdef ESP8266
    volatile bool heartbeatDue;
#else
    std::atomic<bool> heartbeatDue;
#endif
};
SSESubscription subscription[SSE_MAX_CHANNELS];
// During firmware update note which subscribed client is updating
SSESubscription *firmwareUpdateSub = NULL;
uint32_t subscriptionCount = 0;

// Performance management - removed redundant connection tracking
#define MIN_REQUEST_INTERVAL_MS 100

// Performance monitoring
static uint32_t request_count = 0;
static uint32_t max_response_time = 0;

#ifdef ESP8266
// ESP8266 is single core / single threaded, no mutex's.
#define TAKE_MUTEX()
#define GIVE_MUTEX()
#else
// ESP32 is multi-core, need to serialize access to JSON buffers
static SemaphoreHandle_t jsonMutex = NULL;
#define TAKE_MUTEX() \
    if (jsonMutex)   \
    xSemaphoreTake(jsonMutex, portMAX_DELAY)
#define GIVE_MUTEX() \
    if (jsonMutex)   \
    xSemaphoreGive(jsonMutex)
#endif

// Serializes the SSE subscriptions between the main loop and tasks that log.
// Take it after the JSON mutex. It is recursive, so SSE code can log and that
// line still reaches the log viewer.
#ifdef ESP8266
struct SSELock
{
    explicit SSELock(bool = true) {}
    explicit operator bool() const { return true; }
};
#else
static SemaphoreHandle_t sseMutex = NULL;
struct SSELock
{
    const bool held;
    explicit SSELock(bool wait = true) : held(xSemaphoreTakeRecursive(sseMutex, wait ? portMAX_DELAY : 0) == pdTRUE) {}
    ~SSELock()
    {
        if (held)
            xSemaphoreGiveRecursive(sseMutex);
    }
    explicit operator bool() const { return held; }
};
#endif

// mDNS update management... re-announcing every 10 minutes.
#define MDNS_ANNOUNCE_TIMEOUT (10 * 60 * 1000)
// But not more often than every 10 seconds if pending updates.
#define MDNS_UPDATE_INTERVAL (10 * 1000)
static _millis_t lastMDNSupdate = 0;
static bool mdnsUpdatePending = false;

// Connection throttling
#define MAX_CONCURRENT_REQUESTS 8
#define REQUEST_TIMEOUT_MS 2000
struct ActiveRequest
{
    IPAddress clientIP;
    _millis_t startTime;
    bool inUse;
};
ActiveRequest activeRequests[MAX_CONCURRENT_REQUESTS];
int activeRequestCount = 0;

#define CLIENT_WRITE_TIMEOUT 500
static char writeBuffer[512];
// Send one SSE event. On failure the client is stopped, and the next
// heartbeat or broadcast removes the subscription. With dropIfFull, a full
// send buffer only loses this event (for the log viewer, which can afford it).
static bool sendSSEEvent(WiFiClient &client, const char *event, const char *data, bool dropIfFull = false)
{
#ifdef ESP32
    // NetworkClient::write() can retry select() for 10 seconds on a stalled
    // browser. Send the whole event in one nonblocking call instead, straight
    // from the caller's strings (lwIP copies them before returning).
    struct iovec parts[] = {
        {(char *)"event: ", 7},
        {(char *)event, strlen(event)},
        {(char *)"\ndata: ", 7},
        {(char *)data, strlen(data)},
        {(char *)"\n\n", 2}};
    struct msghdr message = {};
    message.msg_iov = parts;
    message.msg_iovlen = 5;
    const ssize_t sent = sendmsg(client.fd(), &message, MSG_DONTWAIT);
    if (sent == (ssize_t)(16 + parts[1].iov_len + parts[3].iov_len))
        return true;
    if (dropIfFull && sent < 0 && errno == EWOULDBLOCK)
        return false; // nothing was written, the stream is still intact
    ESP_LOGW(TAG, "Failed writing SSE %s event, sent %d (out of %d); errno %d; connection closed.", event, (int)sent, (int)(16 + parts[1].iov_len + parts[3].iov_len), errno);
#else
    (void)dropIfFull; // ESP8266 writes wait until sent or timed out
    client.flush();   // make sure previous data all sent.
    size_t length = snprintf_P(writeBuffer, sizeof(writeBuffer), PSTR("event: %s\ndata: %s\n\n"), event, data);
    if (length < sizeof(writeBuffer) ? client.write(writeBuffer, length) == length
                                     : client.printf("event: %s\ndata: %s\n\n", event, data) == length)
        return true;
    ESP_LOGW(TAG, "Failed writing SSE %s event, length %d; errno %d; connection closed.", event, (int)length, errno);
#endif
    client.stop();
    return false;
}

// Helper functions for connection throttling
bool registerRequest()
{
    IPAddress clientIP = server.client().remoteIP();
    _millis_t now = _millis();

    // Clean up timed-out requests
    for (int i = 0; i < MAX_CONCURRENT_REQUESTS; i++)
    {
        if (activeRequests[i].inUse && (now - activeRequests[i].startTime > REQUEST_TIMEOUT_MS))
        {
            ESP_LOGD(TAG, "Request timeout for client %s", activeRequests[i].clientIP.toString().c_str());
            activeRequests[i].inUse = false;
            activeRequestCount--;
        }
    }

    // Check if we're at capacity
    if (activeRequestCount >= MAX_CONCURRENT_REQUESTS)
    {
        ESP_LOGE(TAG, "Max concurrent requests reached, rejecting %s", clientIP.toString().c_str());
        return false;
    }

    // Find a free slot
    for (int i = 0; i < MAX_CONCURRENT_REQUESTS; i++)
    {
        if (!activeRequests[i].inUse)
        {
            activeRequests[i].clientIP = clientIP;
            activeRequests[i].startTime = now;
            activeRequests[i].inUse = true;
            activeRequestCount++;
            return true;
        }
    }

    return false;
}

void unregisterRequest()
{
    IPAddress clientIP = server.client().remoteIP();

    for (int i = 0; i < MAX_CONCURRENT_REQUESTS; i++)
    {
        if (activeRequests[i].inUse && activeRequests[i].clientIP == clientIP)
        {
            activeRequests[i].inUse = false;
            if (activeRequestCount > 0)
                activeRequestCount--; // Prevent negative count
            break;
        }
    }
}

void notify_new_ipv4_address()
{
    TAKE_MUTEX();
    new_ipv4_address = true;
    GIVE_MUTEX();
};

#ifndef ESP8266
void notify_new_ipv6_address()
{
    TAKE_MUTEX();
    new_ipv6_address = true;
    GIVE_MUTEX();
};
#endif

#ifndef ESP8266
String *ratgdoAuthenticate(HTTPAuthMethod mode, String enteredUsernameOrReq, String extraParams[])
{
    // ESP_LOGI(TAG, "Auth method: %d", mode);                // DIGEST_AUTH
    // ESP_LOGI(TAG, "User: %s", enteredUsernameOrReq);       // Username
    // ESP_LOGI(TAG, "Param 0: %s", extraParams[0].c_str());  // Realm
    // ESP_LOGI(TAG, "Param 1: %s", extraParams[1].c_str());  // URI
    if (mode != BASIC_AUTH && mode != DIGEST_AUTH)
    {
        // WebServer accepts OTHER_AUTH if we return a value, without checking a password
        return nullptr;
    }
    String *pw = new String(read_door_str(nvram_ratgdo_pw, "password").c_str());
    return pw;
}
#endif

// Returns false if a 401 challenge was sent.
static bool requestAuthenticated()
{
    if (userConfig->getPasswordRequired())
    {
        if (server.hasHeader("X-API-Key"))
        {
            // This X-API-Key method is workaround for Safari web browser not supporting Digest Authentication properly.
            if (strcmp(server.header("X-API-Key").c_str(), userConfig->getwwwCredentials()) != 0)
            {
                ESP_LOGW(TAG, "X-API-Key authentication request failed");
                server.send(403, "text/plain", "Unauthorized API Key");
                return false;
            }
        }
#ifdef ESP8266
        else if (!server.authenticateDigest(userConfig->getwwwUsername(), userConfig->getwwwCredentials()))
#else
        else if (!server.authenticate(ratgdoAuthenticate))
#endif
        {
            ESP_LOGW(TAG, "Authentication request failed");
            server.requestAuthentication(DIGEST_AUTH, www_realm);
            return false;
        }
    }
    return true;
}

static bool isAuthenticated()
{
    return !userConfig->getPasswordRequired() ||
           (server.hasHeader("X-API-Key") && strcmp(server.header("X-API-Key").c_str(), userConfig->getwwwCredentials()) == 0) ||
#ifdef ESP8266
           server.authenticateDigest(userConfig->getwwwUsername(), userConfig->getwwwCredentials());
#else
           server.authenticate(ratgdoAuthenticate);
#endif
}

void web_loop()
{
    if (!web_setup_done)
        return;
    if (recoverStoppedOTAServices())
        return;

    static bool lastIncludeSensitive = false;
    bool includeSensitive = !protectSensitive || isAuthenticated();
    bool authChanged = includeSensitive != lastIncludeSensitive;
    if (authChanged)
    {
        lastIncludeSensitive = includeSensitive;
        ESP_LOGD(TAG, "Include Sensitive data: %s", includeSensitive ? "true" : "false");
    }
    static char *json = status_json;
    _millis_t upTime = _millis();
    static _millis_t last_request_time = 0;

    // manage frequency of mDNS updates
    if (mdnsUpdatePending)
    {
        if (upTime - lastMDNSupdate > MDNS_UPDATE_INTERVAL || authChanged)
        {
            // This function also resets mdnsUpdatePending and lastMDNSupdate.
            add_dynamic_mdns();
        }
    }
    else if (upTime - lastMDNSupdate > MDNS_ANNOUNCE_TIMEOUT)
    {
        // if it has been more than MDNS_ANNOUNCE_TIMEOUT since last update, re-announce
        add_dynamic_mdns();
    }

    TAKE_MUTEX();
    JSON_START(json);
    bool doorUpdateTimesIncluded = false;
    if (garage_door.active && garage_door.current_state != lastDoorState)
    {
        ESP_LOGD(TAG, "Current Door State changing from %s to %s", DOOR_STATE(lastDoorState), DOOR_STATE(garage_door.current_state));
        if (enableNTP && clockSet)
        {
            time_t timeNow = time(NULL);
            if (lastDoorState == 0xff)
            {
                // initialize with saved time.
                // lastDoorUpdateAt is milliseconds relative to system reboot time.
                lastDoorUpdateAt = (userConfig->getDoorUpdateAt() != 0) ? ((userConfig->getDoorUpdateAt() - timeNow) * 1000) + upTime : 0;
                lastDoorOpenAt = (userConfig->getDoorOpenAt() != 0) ? ((userConfig->getDoorOpenAt() - timeNow) * 1000) + upTime : 0;
                lastDoorCloseAt = (userConfig->getDoorCloseAt() != 0) ? ((userConfig->getDoorCloseAt() - timeNow) * 1000) + upTime : 0;
            }
            else
            {
                // first state change after a reboot, so really is a state change.
                lastDoorUpdateAt = upTime;
                userConfig->set(cfg_doorUpdateAt, (int)timeNow);
                if (garage_door.current_state == GarageDoorCurrentState::CURR_OPEN)
                {
                    lastDoorOpenAt = upTime;
                    userConfig->set(cfg_doorOpenAt, (int)timeNow);
                }
                if (garage_door.current_state == GarageDoorCurrentState::CURR_CLOSED)
                {
                    lastDoorCloseAt = upTime;
                    userConfig->set(cfg_doorCloseAt, (int)timeNow);
                }
                ESP8266_SAVE_CONFIG();
            }
        }
        else
        {
            // No realtime set, use upTime.
            lastDoorUpdateAt = (lastDoorState == 0xff) ? 0 : upTime;
            if (garage_door.current_state == GarageDoorCurrentState::CURR_OPEN)
                lastDoorOpenAt = lastDoorUpdateAt;
            if (garage_door.current_state == GarageDoorCurrentState::CURR_CLOSED)
                lastDoorCloseAt = lastDoorUpdateAt;
        }
        lastDoorState = garage_door.current_state;
        // We send milliseconds relative to current time... ie updated X milliseconds ago
        // First time through, zero offset from upTime, which is when we last rebooted)
        JSON_ADD_INT(cfg_doorUpdateAt, includeSensitive ? (upTime - lastDoorUpdateAt) : upTime);
        JSON_ADD_INT(cfg_doorOpenAt, includeSensitive ? (upTime - lastDoorOpenAt) : upTime);
        JSON_ADD_INT(cfg_doorCloseAt, includeSensitive ? (upTime - lastDoorCloseAt) : upTime);
        doorUpdateTimesIncluded = true;
    }

    if (authChanged)
    {
        // Authentication state changed (from on to off or vice versa). Update the sensitive information for the client.
        JSON_ADD_STR(status_macAddress, includeSensitive ? WiFi.macAddress().c_str() : authRequired);
        JSON_ADD_STR(status_wifiBSSID, includeSensitive ? WiFi.BSSIDstr().c_str() : authRequired);
        if (!doorUpdateTimesIncluded)
        {
            JSON_ADD_INT(cfg_doorUpdateAt, includeSensitive ? (upTime - lastDoorUpdateAt) : upTime);
            JSON_ADD_INT(cfg_doorOpenAt, includeSensitive ? (upTime - lastDoorOpenAt) : upTime);
            JSON_ADD_INT(cfg_doorCloseAt, includeSensitive ? (upTime - lastDoorCloseAt) : upTime);
        }
        // Reseting these to UNKNOWN forces them to be reported again... down below
        last_reported_garage_door.current_state = static_cast<decltype(last_reported_garage_door.current_state)>(0xff);
        last_reported_garage_door.current_lock = static_cast<decltype(last_reported_garage_door.current_lock)>(0xff);
        last_reported_garage_door.light = !garage_door.light;
        last_reported_garage_door.motion = !garage_door.motion;
        last_reported_garage_door.obstructed = !garage_door.obstructed;
#ifdef RATGDO32_DISCO
        last_reported_assist_laser = !laser.state();
#endif
        last_reported_garage_door.ttcActive = UINT32_MAX;
        last_reported_garage_door.openingsCount = UINT32_MAX;
        last_reported_garage_door.builtInTTCremaining = UINT32_MAX;
        last_reported_garage_door.builtInTTChold = !garage_door.builtInTTChold;
#ifdef RATGDO_ENCODER
        last_reported_garage_door.manuallyOperated = !garage_door.manuallyOperated;
        last_reported_garage_door.encoder_door_position = static_cast<decltype(last_reported_garage_door.encoder_door_position)>(0xff);
#endif
    }
#ifdef RATGDO32_DISCO
    // Feature not available on ESP8266
    if (garage_door.has_distance_sensor)
    {
        if (vehicleStatusChange || authChanged)
        {
            vehicleStatusChange = false;
            JSON_ADD_STR(status_vehicleStatus, includeSensitive ? vehicleStatus : authRequired);
        }
        if (includeSensitive)
        {
            JSON_ADD_BOOL_C(status_assistLaser, laser.state(), last_reported_assist_laser);
        }
    }
#endif
    // Conditional macros, only add if value has changed
    JSON_ADD_BOOL_C(status_paired, homekit_is_paired(), last_reported_paired);
    JSON_ADD_STR_C(status_garageDoorState, includeSensitive ? DOOR_STATE(garage_door.current_state) : authRequired, garage_door.current_state, last_reported_garage_door.current_state);
    JSON_ADD_STR_C(status_garageLockState, includeSensitive ? REMOTES_STATE(garage_door.current_lock) : authRequired, garage_door.current_lock, last_reported_garage_door.current_lock);
    if (includeSensitive)
    {
        JSON_ADD_BOOL_C(status_garageLightOn, garage_door.light, last_reported_garage_door.light);
        JSON_ADD_BOOL_C(status_garageMotion, garage_door.motion, last_reported_garage_door.motion);
        JSON_ADD_BOOL_C(status_garageObstructed, garage_door.obstructed, last_reported_garage_door.obstructed);
    }
    JSON_ADD_BOOL_C(status_pinBasedObst, garage_door.pinModeObstructionSensor, last_reported_garage_door.pinModeObstructionSensor);
    JSON_ADD_BOOL_C(status_garageSec1Emulated, garage_door.wallPanelEmulated, last_reported_garage_door.wallPanelEmulated);
    if (doorControlType == DOOR_CONTROL_SEC_PLUS_V2)
    {
        JSON_ADD_INT_C(status_batteryState, garage_door.batteryState, last_reported_garage_door.batteryState);
        JSON_ADD_INT_C(status_openingsCount, includeSensitive ? garage_door.openingsCount : 0, last_reported_garage_door.openingsCount);
        JSON_ADD_INT_C(cfg_builtInTTC, garage_door.builtInTTC, last_reported_garage_door.builtInTTC);
        JSON_ADD_INT_C(status_builtInTTCremaining, includeSensitive ? garage_door.builtInTTCremaining : 0, last_reported_garage_door.builtInTTCremaining);
        if (includeSensitive)
        {
            JSON_ADD_BOOL_C(status_builtInTTChold, garage_door.builtInTTChold, last_reported_garage_door.builtInTTChold);
        }
    }
    JSON_ADD_INT_C(status_openDuration, garage_door.openDuration, last_reported_garage_door.openDuration);
    JSON_ADD_INT_C(status_closeDuration, garage_door.closeDuration, last_reported_garage_door.closeDuration);
    JSON_ADD_INT_C(status_ttcActive, includeSensitive ? is_ttc_active() : 0, last_reported_garage_door.ttcActive);
    if (new_ipv4_address)
    {
        JSON_ADD_STR(cfg_localIP, userConfig->getLocalIP());
        JSON_ADD_STR(cfg_subnetMask, userConfig->getSubnetMask());
        JSON_ADD_STR(cfg_gatewayIP, userConfig->getGatewayIP());
        JSON_ADD_STR(cfg_nameserverIP, userConfig->getNameserverIP());
        new_ipv4_address = false;
    }
#ifdef RATGDO_ENCODER
    if (includeSensitive)
    {
        JSON_ADD_BOOL_C(status_manuallyOperated, garage_door.manuallyOperated, last_reported_garage_door.manuallyOperated);
    }
    if (encoder_enabled)
    {
        JSON_ADD_INT_C(status_encDoorPosition, includeSensitive ? garage_door.encoder_door_position : 0xFF, last_reported_garage_door.encoder_door_position);
    }
#endif

#ifndef ESP8266
    if (new_ipv6_address)
    {
        JSON_ADD_STR(status_ipv6Addresses, ipv6_addresses);
        new_ipv6_address = false;
    }
#endif
    // got any json?
    if (strlen(json) > 2)
    {
        // Have we added anything to the JSON string?
        JSON_ADD_INT(status_upTime, upTime);
        JSON_ADD_BOOL(status_includeSensitive, includeSensitive);
        JSON_END();
        if (strlen(json) > STATUS_JSON_BUFFER_SIZE * 8 / 10)
        {
            ESP_LOGW(TAG, "WARNING web_loop JSON length: %d is over 80%% of available buffer", strlen(json));
        }
        JSON_REMOVE_NL(json);
        if (!firmwareUpdateSub) // Only send if we are not in middle of firmware upgrade.
            SSEBroadcastState(json);

        mdnsUpdatePending = true;
    }
    GIVE_MUTEX();
    sendSSEHeartbeats();
    static time_t mdnsDoorUpdateAt = 0;
    if (lastDoorUpdateAt && !mdnsDoorUpdateAt)
    {
        // First time setting it... subsequent changes handled above.
        mdnsDoorUpdateAt = lastDoorUpdateAt;
        mdnsUpdatePending = true;
    }
    // Rate limiting - minimum interval between requests
    _millis_t current_time = _millis();
    if (current_time - last_request_time < MIN_REQUEST_INTERVAL_MS)
    {
        return; // Skip this cycle to enforce rate limit
    }

    server.handleClient();
    // Update last request time after handling client
    last_request_time = current_time;
}

void setup_web()
{
    if (web_setup_done)
        return;

    ESP_LOGI(TAG, "=== Starting HTTP web server ===");
#ifndef USE_GDOLIB
    if (!garage_door.active)
    {
        // Garage door should be active by now (will have set door state, etc.)
        // If for some reason it is not, send a get status command (Sec+ 2.0 doors only)
        ESP_LOGI(TAG, "Garage door comms not active yet, sending a getStatus to recover");
        send_get_status();
    }
#endif
    IRAM_START(TAG);
    // IRAM heap is used only for allocating globals, to leave as much regular heap
    // available during operations.  We need to carefully monitor useage so as not
    // to exceed available IRAM.  We can adjust the LOG_BUFFER_SIZE (in log.h) if we
    // need to make more space available for initialization.
#ifndef ESP8266
    // We allocated json as a global block.  We are on dual core CPU.  We need to serialize access to the resource.
    jsonMutex = xSemaphoreCreateMutex();
    sseMutex = xSemaphoreCreateRecursiveMutex();
#endif
    last_reported_paired = homekit_is_paired();

    if (!garage_door.has_motion_sensor && (bool)motionTriggers.bit.motion)
    {
        // If we do not have a motion sensor, disable motion sensing setting
        motionTriggers.bit.motion = 0;
        userConfig->set(cfg_motionTriggers, motionTriggers.asInt);
        ESP8266_SAVE_CONFIG();
    }

    ESP_LOGI(TAG, "Has motion sensor %s, Triggers... motion %d, obstruction %d, light key %d, door key %d, lock key %d (asInt: %d)",
             garage_door.has_motion_sensor ? "true" : "false",
             motionTriggers.bit.motion,
             motionTriggers.bit.obstruction,
             motionTriggers.bit.lightKey,
             motionTriggers.bit.doorKey,
             motionTriggers.bit.lockKey,
             motionTriggers.asInt);
    lastDoorUpdateAt = 0;
    lastDoorOpenAt = 0;
    lastDoorCloseAt = 0;
    lastDoorState = (GarageDoorCurrentState)0xff;

    ESP_LOGI(TAG, "Registering URI handlers");
    server.on("/update", HTTP_POST, handle_update, handle_firmware_upload);
    server.onNotFound(handle_everything);
    // here the list of headers to be recorded
    const char *headerkeys[] = {"If-None-Match", "X-API-Key"};
    size_t headerkeyssize = sizeof(headerkeys) / sizeof(char *);
    // ask server to track these headers
    server.collectHeaders(headerkeys, headerkeyssize);
    server.begin();
    // initialize all the Server-Sent Events (SSE) slots.
    for (uint32_t i = 0; i < SSE_MAX_CHANNELS; i++)
    {
        subscription[i].SSEconnected = false;
        subscription[i].clientIP = INADDR_NONE;
        subscription[i].clientUUID.clear();
    }

    // Initialize connection tracking
    for (int i = 0; i < MAX_CONCURRENT_REQUESTS; i++)
    {
        activeRequests[i].inUse = false;
    }
    activeRequestCount = 0;

    IRAM_END(TAG);

    if (MDNS.addService("http", "tcp", 80))
    {
        ESP_LOGI(TAG, "Added MDNS service for _http._tcp on port 80");
    }
    else
    {
        ESP_LOGE(TAG, "Failed to add MDNS service for _http._tcp on port 80");
    }

    if (MDNS.addService("ratgdo", "tcp", 80))
    {
        ESP_LOGI(TAG, "Added MDNS service for _ratgdo._tcp on port 80");
        add_static_mdns();
        add_dynamic_mdns();
    }
    else
    {
        ESP_LOGE(TAG, "Failed to add MDNS service for _ratgdo._tcp on port 80");
    }

    protectSensitive = userConfig->getProtectSensitive();
    web_setup_done = true;
    return;
}

void handle_notfound()
{
    ESP_LOGD(TAG, "Sending 404 Not Found for: %s with method: %s to client: %s", server.uri().c_str(), http_methods[server.method()], server.client().remoteIP().toString().c_str());
    server.send_P(404, type_txt, response404);
    return;
}

void handle_auth()
{
    if (!requestAuthenticated())
        return;
    server.send_P(200, type_txt, PSTR("Authenticated"));
    return;
}

void handle_reset()
{
    if (!requestAuthenticated())
        return;
    ESP_LOGI(TAG, "... reset requested");
#ifdef ESP8266
    homekit_storage_reset();
#else
    homekit_unpair();
#endif
    server.client().setNoDelay(true);
    server.send_P(200, type_txt, PSTR("Device has been un-paired from HomeKit. Rebooting...\n"));
    // Allow time to process send() before terminating web server...
    delay(500);
    server.stop();
    sync_and_restart();
    return;
}

void handle_reboot()
{
    const char *resp = "Rebooting...\n";
    server.client().setNoDelay(true);
    server.send(200, type_txt, resp);
    // Allow time to process send() before terminating web server...
    delay(500);
    server.stop();
    sync_and_restart();
    return;
}

void load_page(const char *page)
{
    IPAddress clientIP = server.client().remoteIP();

    if ((strlen(page) > 6) && !strcmp(&page[strlen(page) - 6], "js.map"))
    {
        // js.map files, also known as JavaScript source maps, are files that provide a mapping between a minified, transpiled,
        // or bundled JavaScript file and its original, uncompressed source code. The browser only requests this if console/debugger
        // is opened. We do not store these locally (as large) and will redirect the browser to load from our GitHub repo.
        if (!strcmp(gitUser, "ratgdo"))
        {
            // If we are building on ratgdo (for published release) then use tagged URL to make sure map file matches the one embedded in the firmware
            strlcpy(writeBuffer, gitTaggedURL, sizeof(writeBuffer));
        }
        else
        {
            // else we are building for our test purposes, point to the raw URL
            strlcpy(writeBuffer, gitRawURL, sizeof(writeBuffer));
        }
        strlcat(writeBuffer, "/src/www", sizeof(writeBuffer));
        strlcat(writeBuffer, page, sizeof(writeBuffer));
        ESP_LOGD(TAG, "Sending 303 redirect to client %s for: %s", clientIP.toString().c_str(), writeBuffer);
        server.sendHeader(F("Location"), writeBuffer);
        server.send_P(303, type_txt, "", 0);
        return;
    }
    else if (find_webcontent(std::string_view(page)) == nullptr)
        return handle_notfound();

    const pageContent *content = find_webcontent(std::string_view(page));
    const unsigned char *data = content->data;
    int length = content->length;
    const char *typeP = content->type;
    const char *crc32 = content->crc32;
    // need local copy as strcmp_P cannot take two PSTR()'s
    char type[MAX_MIME_TYPE_LEN];
    strncpy_P(type, typeP, MAX_MIME_TYPE_LEN);

    bool cache = false;
    char cacheHdr[24] = "no-cache, no-store";
    char matchHdr[8] = "";
    if ((CACHE_CONTROL > 0) &&
        (!strcmp_P(type, type_css) || !strcmp_P(type, type_html) || !strcmp_P(type, type_js) || strstr_P(type, PSTR("image"))))
    {
        snprintf_P(cacheHdr, sizeof(cacheHdr), PSTR("max-age=%d"), CACHE_CONTROL);
        cache = true;
    }
    if (server.hasHeader(F("If-None-Match")))
        strlcpy(matchHdr, server.header(F("If-None-Match")).c_str(), sizeof(matchHdr));

    HTTPMethod method = server.method();
    if (strcmp(crc32, matchHdr))
    {
        server.sendHeader(F("Content-Encoding"), F("gzip"));
        server.sendHeader(F("Cache-Control"), cacheHdr);
        if (cache)
            server.sendHeader(F("ETag"), crc32);
        if (method == HTTP_HEAD)
        {
            ESP_LOGD(TAG, "Client %s requesting: %s (HTTP_HEAD, type: %s)", clientIP.toString().c_str(), page, type);
            server.send_P(200, type, "", 0);
        }
        else
        {
            ESP_LOGD(TAG, "Client %s requesting: %s (HTTP_GET, type: %s, length: %d)", clientIP.toString().c_str(), page, type, length);
            server.send_P(200, type, reinterpret_cast<const char *>(data), length);
        }
    }
    else
    {
        ESP_LOGD(TAG, "Sending 304 not modified to client %s requesting: %s (method: %s, type: %s)", clientIP.toString().c_str(), page, http_methods[method], type);
        server.send_P(304, type, "", 0);
    }
    return;
}

void handle_everything()
{
    // Connection throttling
    if (!registerRequest())
    {
        server.send(503, type_txt, response503);
        ESP_LOGW(TAG, "Reject request, server too busy (handle_everything)");
        return;
    }

    HTTPMethod method = server.method();
    String page = server.uri();
    const char *uri = page.c_str();

    // too verbose... ESP_LOGI(TAG, "Handle everything for %s", uri);
    if (const auto *handler = find_builtInHandler(std::string_view(uri)))
    {
        // requested page matches one of our built-in handlers
        ESP_LOGD(TAG, "Client %s requesting: %s (method: %s)", server.client().remoteIP().toString().c_str(), uri, http_methods[method]);
        if (method == handler->first)
        {
            // WiFi provisioning is unauthenticated in Soft AP mode, but must
            // require credentials once the device is on the LAN.
            if (!softAPmode &&
                (!strcmp(uri, "/setssid") || !strcmp(uri, "/wifinets") ||
                 !strcmp(uri, "/rescan") || !strcmp(uri, "/wifiap")))
            {
                if (!requestAuthenticated())
                {
                    unregisterRequest();
                    return;
                }
            }
            handler->second();
        }
        else
        {
            handle_notfound();
        }
        unregisterRequest();
        return;
    }
    else if ((method == HTTP_GET) && (!strncmp_P(uri, restEvents, strlen(restEvents))))
    {
        // Request for "/rest/events/" with a channel number appended
        uri += strlen(restEvents);
        uint32_t channel = atoi(uri);
        if (channel < SSE_MAX_CHANNELS)
        {
            SSEHandler(channel);
        }
        else
        {
            handle_notfound();
        }
        unregisterRequest();
        return;
    }
    else if (method == HTTP_GET || method == HTTP_HEAD)
    {
        // HTTP_GET that does not match a built-in handler
        if (!softAPmode && page.equals("/wifiap.html"))
        {
            if (!requestAuthenticated())
            {
                unregisterRequest();
                return;
            }
        }
        if (page.equals("/"))
        {
            load_page("/index.html");
        }
        else
        {
            load_page(uri);
        }
        unregisterRequest();
        return;
    }
    // it is a HTTP_POST for unknown URI
    handle_notfound();
    unregisterRequest();
    return;
}

void build_status_json(char *json)
{
    // Build the JSON string
    bool includeSensitive = !protectSensitive || isAuthenticated();
    _millis_t upTime = _millis();

    JSON_START(json);
    JSON_ADD_STR(status_gitRepo, gitRepo);
    JSON_ADD_INT(status_upTime, upTime);
    JSON_ADD_STR(status_manufacturer, MANUF_NAME);
#ifdef RATGDO32_DISCO
    JSON_ADD_STR(status_model, garage_door.has_distance_sensor ? MODEL_NAME_DISCO : MODEL_NAME);
#else
    JSON_ADD_STR(status_model, MODEL_NAME);
#endif
    JSON_ADD_STR(cfg_deviceName, userConfig->getDeviceName());
    JSON_ADD_STR(status_userName, userConfig->getwwwUsername());
    JSON_ADD_BOOL(status_paired, homekit_is_paired());
    JSON_ADD_STR(status_firmwareVersion, std::string(AUTO_VERSION).c_str());
    JSON_ADD_STR(cfg_localIP, userConfig->getLocalIP());
    JSON_ADD_STR(cfg_subnetMask, userConfig->getSubnetMask());
    JSON_ADD_STR(cfg_gatewayIP, userConfig->getGatewayIP());
    JSON_ADD_STR(cfg_nameserverIP, userConfig->getNameserverIP());
    new_ipv4_address = false;
    JSON_ADD_STR(status_macAddress, includeSensitive ? WiFi.macAddress().c_str() : authRequired);
    JSON_ADD_STR(status_wifiSSID, WiFi.SSID().c_str());
    JSON_ADD_STR(status_wifiRSSI, (std::to_string(WiFi.RSSI()) + " dBm, Channel " + std::to_string(WiFi.channel())).c_str());
    JSON_ADD_STR(status_wifiBSSID, includeSensitive ? WiFi.BSSIDstr().c_str() : authRequired);
#ifdef ESP8266
    JSON_ADD_BOOL(status_lockedAP, wifiConf.bssid_set);
#else
    JSON_ADD_BOOL(status_lockedAP, false);
#endif
    JSON_ADD_INT(cfg_wifiPower, userConfig->getWifiPower());
    JSON_ADD_INT(cfg_GDOSecurityType, (uint32_t)userConfig->getGDOSecurityType());
    JSON_ADD_BOOL(status_garageSec1Emulated, garage_door.wallPanelEmulated);
    JSON_ADD_STR(status_garageDoorState, includeSensitive ? (garage_door.active ? DOOR_STATE(garage_door.current_state) : DOOR_STATE(255)) : authRequired);
    JSON_ADD_STR(status_garageLockState, includeSensitive ? REMOTES_STATE(garage_door.current_lock) : authRequired);
    JSON_ADD_BOOL(status_garageLightOn, includeSensitive ? garage_door.light : false);
    JSON_ADD_BOOL(status_garageMotion, includeSensitive ? garage_door.motion : false);
    JSON_ADD_BOOL(status_garageObstructed, includeSensitive ? garage_door.obstructed : false);
    JSON_ADD_BOOL(status_pinBasedObst, garage_door.pinModeObstructionSensor);
    JSON_ADD_BOOL(cfg_passwordRequired, userConfig->getPasswordRequired());
    JSON_ADD_BOOL(cfg_protectSensitive, protectSensitive);
    JSON_ADD_BOOL(status_includeSensitive, includeSensitive);
    JSON_ADD_INT(cfg_rebootSeconds, (uint32_t)userConfig->getRebootSeconds());
    JSON_ADD_INT(status_freeHeap, free_heap);
    JSON_ADD_INT(status_minHeap, min_heap);
#ifndef ESP8266
    JSON_ADD_INT(status_maxAllocHeap, max_alloc_heap);
#endif
    JSON_ADD_INT(status_crashCount, abs(crashCount));
    JSON_ADD_BOOL(cfg_staticIP, userConfig->getStaticIP());
    JSON_ADD_BOOL(cfg_syslogEn, userConfig->getSyslogEn());
    JSON_ADD_STR(cfg_syslogIP, userConfig->getSyslogIP());
    JSON_ADD_INT(cfg_syslogPort, userConfig->getSyslogPort());
    JSON_ADD_INT(cfg_syslogFacility, userConfig->getSyslogFacility());
    JSON_ADD_INT(cfg_logLevel, userConfig->getLogLevel());
    JSON_ADD_INT(cfg_TTCseconds, userConfig->getTTCseconds());
    JSON_ADD_BOOL(cfg_TTClight, userConfig->getTTClight());
    JSON_ADD_BOOL(cfg_lightHomeKit, userConfig->getLightHomeKit());
    JSON_ADD_INT(cfg_motionTriggers, (uint32_t)motionTriggers.asInt);
    JSON_ADD_INT(cfg_LEDidle, userConfig->getLEDidle());
    // We send milliseconds relative to current time... ie updated X milliseconds ago
    JSON_ADD_INT(cfg_doorUpdateAt, includeSensitive ? (upTime - lastDoorUpdateAt) : upTime);
    JSON_ADD_INT(cfg_doorOpenAt, includeSensitive ? (upTime - lastDoorOpenAt) : upTime);
    JSON_ADD_INT(cfg_doorCloseAt, includeSensitive ? (upTime - lastDoorCloseAt) : upTime);
    JSON_ADD_BOOL(cfg_reverseOnStop, userConfig->getReverseOnStop());
    JSON_ADD_BOOL(cfg_enableNTP, enableNTP);
    if (enableNTP)
    {
        if (clockSet)
        {
            JSON_ADD_INT(status_serverTime, time(NULL));
        }
        JSON_ADD_STR(cfg_ntpServer, userConfig->getNTPServer());
        JSON_ADD_STR(cfg_timeZone, userConfig->getTimeZone());
    }
    JSON_ADD_BOOL(cfg_dcOpenClose, userConfig->getDCOpenClose());
    JSON_ADD_BOOL(cfg_dcBypassTTC, userConfig->getDCBypassTTC());
    JSON_ADD_BOOL(cfg_obstFromStatus, userConfig->getObstFromStatus());
    JSON_ADD_INT(cfg_dcDebounceDuration, userConfig->getDCDebounceDuration());
    if (STATUS_DOOR_PIN >= 0)
    {
        JSON_ADD_BOOL(cfg_wpDisconnectOnTx, userConfig->getWpDisconnectOnTx());
    }
#ifdef RATGDO_ENCODER
    JSON_ADD_BOOL(status_manuallyOperated, includeSensitive ? garage_door.manuallyOperated : false);
    JSON_ADD_BOOL(cfg_encoderEnabled, encoder_enabled);
    JSON_ADD_BOOL(cfg_encoderReversed, userConfig->getEncoderReversed());
    if (encoder_enabled)
    {
        JSON_ADD_INT(status_encSteps, includeSensitive ? (int32_t)encoder_last_step() : 0);
        JSON_ADD_INT(status_encDoorPosition, includeSensitive ? (int32_t)garage_door.encoder_door_position : 0xFF);
    }
#endif
    JSON_ADD_STR(status_qrPayload, qrPayload);
    if (doorControlType == DOOR_CONTROL_SEC_PLUS_V2)
    {
        JSON_ADD_INT(status_batteryState, garage_door.batteryState);
        JSON_ADD_INT(status_openingsCount, includeSensitive ? garage_door.openingsCount : 0);
        JSON_ADD_INT(cfg_builtInTTC, userConfig->getBuiltInTTC());
        JSON_ADD_INT(status_builtInTTCremaining, includeSensitive ? garage_door.builtInTTCremaining : 0);
        if (includeSensitive)
        {
            JSON_ADD_BOOL(status_builtInTTChold, garage_door.builtInTTChold);
        }
        JSON_ADD_BOOL(cfg_useToggle, userConfig->getUseToggle());
#ifndef USE_GDOLIB
        JSON_ADD_STR(status_gdoFirmware, gdoFirmwareVersion);
#endif // USE_GDOLIB
    }
    if (garage_door.openDuration)
    {
        JSON_ADD_INT(status_openDuration, garage_door.openDuration);
        snprintf_P(writeBuffer, sizeof(writeBuffer), PSTR("{ \"max\": %d, \"count\": %d, \"duration\": [ %d, %d, %d, %d, %d, %d ] }"),
                   openHistory.max, openHistory.count,
                   OPEN_HISTORY(1), OPEN_HISTORY(2), OPEN_HISTORY(3), OPEN_HISTORY(4), OPEN_HISTORY(5), OPEN_HISTORY(6));
        JSON_ADD_RAW(status_openHistory, writeBuffer);
    }
    if (garage_door.closeDuration)
    {
        JSON_ADD_INT(status_closeDuration, garage_door.closeDuration);
        snprintf_P(writeBuffer, sizeof(writeBuffer), PSTR("{ \"max\": %d, \"count\": %d, \"duration\": [ %d, %d, %d, %d, %d, %d ] }"),
                   closeHistory.max, closeHistory.count,
                   CLOSE_HISTORY(1), CLOSE_HISTORY(2), CLOSE_HISTORY(3), CLOSE_HISTORY(4), CLOSE_HISTORY(5), CLOSE_HISTORY(6));
        JSON_ADD_RAW(status_closeHistory, writeBuffer);
    }
#ifdef ESP8266
#define accessoryID arduino_homekit_get_running_server() ? arduino_homekit_get_running_server()->accessory_id : "Inactive"
#define clientCount arduino_homekit_get_running_server() ? arduino_homekit_get_running_server()->nfds : 0
    JSON_ADD_STR(status_accessoryID, accessoryID);
    JSON_ADD_INT(status_clients, clientCount);
    JSON_ADD_BOOL(status_lockedAP, wifiConf.bssid_set);
    JSON_ADD_INT(cfg_wifiPhyMode, userConfig->getWifiPhyMode());
    JSON_ADD_INT(status_minStack, ESP.getFreeContStack());
#else
    JSON_ADD_INT(status_minStack, static_cast<uint32_t>(uxTaskGetStackHighWaterMark(nullptr)));
    if (homespanTask != nullptr)
    {
        JSON_ADD_INT(status_minHomeSpanStack, static_cast<uint32_t>(uxTaskGetStackHighWaterMark(homespanTask)));
    }
    JSON_ADD_INT(cfg_occupancyDuration, userConfig->getOccupancyDuration());
    JSON_ADD_BOOL(cfg_enableIPv6, userConfig->getEnableIPv6());
    JSON_ADD_STR(status_ipv6Addresses, ipv6_addresses);
    new_ipv6_address = false;
#ifdef RATGDO32_DISCO
    JSON_ADD_BOOL(status_distanceSensor, garage_door.has_distance_sensor);
    if (garage_door.has_distance_sensor)
    {
        JSON_ADD_STR(status_vehicleStatus, includeSensitive ? vehicleStatus : authRequired);
        JSON_ADD_INT(status_vehicleDist, includeSensitive ? (uint32_t)vehicleDistance : 0);
        last_reported_assist_laser = laser.state();
        if (includeSensitive)
        {
            JSON_ADD_BOOL(status_assistLaser, last_reported_assist_laser);
        }
    }
    JSON_ADD_BOOL(cfg_vehicleHomeKit, userConfig->getVehicleHomeKit());
    JSON_ADD_BOOL(cfg_vehicleOccupancyHomeKit, userConfig->getVehicleOccupancyHomeKit());
    JSON_ADD_BOOL(cfg_vehicleArrivingHomeKit, userConfig->getVehicleArrivingHomeKit());
    JSON_ADD_BOOL(cfg_vehicleDepartingHomeKit, userConfig->getVehicleDepartingHomeKit());
    JSON_ADD_INT(cfg_vehicleThreshold, userConfig->getVehicleThreshold());
    if (LASER_PIN >= 0)
    {
        JSON_ADD_BOOL(cfg_laserEnabled, userConfig->getLaserEnabled());
        JSON_ADD_BOOL(cfg_laserHomeKit, userConfig->getLaserHomeKit());
        JSON_ADD_BOOL(cfg_laserOnDoorOpen, userConfig->getLaserOnDoorOpen());
    }
    JSON_ADD_INT(cfg_assistDuration, userConfig->getAssistDuration());
    JSON_ADD_BOOL(cfg_TTCsound, userConfig->getTTCsound());
#endif
    JSON_ADD_BOOL(cfg_homespanCLI, userConfig->getEnableHomeSpanCLI());
    JSON_ADD_BOOL(cfg_motionHomeKit, userConfig->getMotionHomeKit());
    JSON_ADD_BOOL(cfg_stopDoorHomeKit, userConfig->getStopDoorHomeKit());
#endif
    JSON_ADD_INT(status_webRequests, request_count);
    JSON_ADD_INT(status_webMaxResponseTime, max_response_time);
    JSON_ADD_INT(status_ttcActive, includeSensitive ? is_ttc_active() : 0);
    JSON_END();
}

void add_static_mdns()
{
    // Values that do not change during runtime
    ESP_LOGD(TAG, "Adding static mDNS TXT records");
    MDNS.addServiceTxt("ratgdo", "tcp", "manufacturer", MANUF_NAME);
#ifdef RATGDO32_DISCO
    MDNS.addServiceTxt("ratgdo", "tcp", "model", garage_door.has_distance_sensor ? MODEL_NAME_DISCO : MODEL_NAME);
#else
    MDNS.addServiceTxt("ratgdo", "tcp", "model", MODEL_NAME);
#endif
    MDNS.addServiceTxt("ratgdo", "tcp", "firmwareVersion", AUTO_VERSION);
    MDNS.addServiceTxt("ratgdo", "tcp", "firmwareDate", __DATE__ " " __TIME__);
    MDNS.addServiceTxt("ratgdo", "tcp", cfg_deviceName, userConfig->getDeviceName());
    MDNS.addServiceTxt("ratgdo", "tcp", "gitRepo", gitRepo);
#ifdef RATGDO32_DISCO
    MDNS.addServiceTxt("ratgdo", "tcp", "distanceSensor", garage_door.has_distance_sensor ? "true" : "false");
#endif
#ifdef RATGDO_ENCODER
    MDNS.addServiceTxt("ratgdo", "tcp", cfg_encoderEnabled, userConfig->getEncoderEnabled() ? "true" : "false");
    MDNS.addServiceTxt("ratgdo", "tcp", cfg_encoderReversed, userConfig->getEncoderReversed() ? "true" : "false");
#endif
}

void add_dynamic_mdns()
{
    // Values that may change during runtime
    ESP_LOGD(TAG, "Updating dynamic mDNS TXT records");
    // Keys must have stable addresses: the map compares pointers, not their contents.
    static std::unordered_map<const char *, std::string> lastValues;
    const auto addTxt = [](const char *key, const char *value)
    {
        const auto previous = lastValues.find(key);
        if (previous != lastValues.end() && previous->second == value)
            return;
        ESP_LOGV(TAG, "Updating mDNS TXT record %s=%s", key, value);
        // Underscore optional for ESP32, must be ommitted for ESP8266
        MDNS.addServiceTxt("ratgdo", "tcp", key, value);
        lastValues[key] = value;
    };
    const auto removeTxt = [](const char *key)
    {
#ifdef ESP8266
        // No leading underscores for ESP8266 mDNS service names
        MDNS.removeServiceTxt("esp8266", "ratgdo", "tcp", key);
#else
        // underscore required for ESP32 mDNS service names when using underlying library API directly
        mdns_service_txt_item_remove("_ratgdo", "_tcp", key);
#endif
        lastValues.erase(key);
    };
    static bool lastProtectSensitive = false;

    _millis_t upTime = _millis();
    addTxt(status_upTime, std::to_string(upTime).c_str());
    addTxt(status_paired, homekit_is_paired() ? "true" : "false");
    addTxt(cfg_protectSensitive, protectSensitive ? "true" : "false");
    if (lastProtectSensitive != protectSensitive)
    {
        lastProtectSensitive = protectSensitive;
        if (protectSensitive)
        {
            ESP_LOGD(TAG, "Removing sensitive mDNS TXT records");
            removeTxt(status_garageDoorState);
            removeTxt(status_garageLockState);
            removeTxt(status_garageLightOn);
            removeTxt(status_garageMotion);
            removeTxt(status_garageObstructed);
            removeTxt(status_openingsCount);
            removeTxt(cfg_doorUpdateAt);
            removeTxt(cfg_doorOpenAt);
            removeTxt(cfg_doorCloseAt);
#ifdef RATGDO32_DISCO
            removeTxt(status_vehicleStatus);
            removeTxt(status_vehicleDist);
#endif
#ifdef RATGDO_ENCODER
            removeTxt(status_encSteps);
            removeTxt(status_encDoorPosition);
            removeTxt(status_manuallyOperated);
#endif
        }
        else
        {
            ESP_LOGD(TAG, "Restoring sensitive mDNS TXT records");
        }
    }
    if (!protectSensitive)
    {
        addTxt(status_garageDoorState, DOOR_STATE(garage_door.current_state));
        addTxt(status_garageLockState, REMOTES_STATE(garage_door.current_lock));
        // We send milliseconds relative to current time... ie updated X milliseconds ago
        addTxt(cfg_doorUpdateAt, std::to_string(upTime - lastDoorUpdateAt).c_str());
        addTxt(cfg_doorOpenAt, std::to_string(upTime - lastDoorOpenAt).c_str());
        addTxt(cfg_doorCloseAt, std::to_string(upTime - lastDoorCloseAt).c_str());
        addTxt(status_garageLightOn, garage_door.light ? "true" : "false");
        addTxt(status_garageMotion, garage_door.motion ? "true" : "false");
        addTxt(status_garageObstructed, garage_door.obstructed ? "true" : "false");
        if (doorControlType == DOOR_CONTROL_SEC_PLUS_V2)
        {
            addTxt(status_openingsCount, std::to_string(garage_door.openingsCount).c_str());
        }
#ifdef RATGDO32_DISCO
        if (garage_door.has_distance_sensor)
        {
            addTxt(status_vehicleStatus, (const char *)vehicleStatus);
            addTxt(status_vehicleDist, std::to_string((uint32_t)vehicleDistance).c_str());
        }
#endif
    }

    if (doorControlType == DOOR_CONTROL_SEC_PLUS_V2)
    {
        addTxt(status_batteryState, std::to_string(garage_door.batteryState).c_str());
        addTxt(cfg_builtInTTC, std::to_string(userConfig->getBuiltInTTC()).c_str());
#ifndef USE_GDOLIB
        addTxt(status_gdoFirmware, (const char *)gdoFirmwareVersion);
#endif // USE_GDOLIB
    }
    addTxt(cfg_TTCseconds, std::to_string(userConfig->getTTCseconds()).c_str());
    addTxt(status_openDuration, std::to_string(garage_door.openDuration).c_str());
    addTxt(status_closeDuration, std::to_string(garage_door.closeDuration).c_str());
    addTxt(cfg_passwordRequired, userConfig->getPasswordRequired() ? "true" : "false");
    if (enableNTP && (bool)clockSet)
    {
        addTxt(status_serverTime, std::to_string(time(NULL)).c_str());
        addTxt(status_serverTimeStr, (const char *)timeString());
        addTxt(cfg_timeZone, userConfig->getTimeZone());
    }
#ifdef RATGDO_ENCODER
    if (encoder_enabled)
    {
        if (!protectSensitive)
        {
            addTxt(status_manuallyOperated, garage_door.manuallyOperated ? "true" : "false");
            addTxt(status_encSteps, std::to_string(encoder_last_step()).c_str());
            addTxt(status_encDoorPosition, std::to_string(garage_door.encoder_door_position).c_str());
        }
    }
#endif
#ifdef ESP8266
    MDNS.announce();
#else
    MDNS.setInstanceName(device_name);
#endif
    mdnsUpdatePending = false;
    lastMDNSupdate = _millis();
}

void handle_status()
{
    _millis_t startTime = _millis();
    uint32_t response_time;
    uint32_t build_time;
    static char *json = status_json;

    TAKE_MUTEX();
    request_count++;
    build_status_json(json);
    build_time = (uint32_t)(_millis() - startTime);

    last_reported_garage_door = garage_door;
    server.sendHeader(F("Cache-Control"), F("no-cache, no-store"));
    server.send_P(200, type_json, json);
    response_time = _millis() - startTime;
    max_response_time = std::max(max_response_time, response_time);
    if (strlen(json) > STATUS_JSON_BUFFER_SIZE * 95 / 100)
    {
        ESP_LOGW(TAG, "WARNING JSON status: %d is over 95%% of available buffer (%d), build time %lums, response time: %lums", strlen(json), STATUS_JSON_BUFFER_SIZE, build_time, response_time);
    }
    else
    {
        ESP_LOGD(TAG, "JSON status: %d (%d%%), build time %lums, response time: %lums", strlen(json), strlen(json) * 100 / STATUS_JSON_BUFFER_SIZE, build_time, response_time);
    }
    GIVE_MUTEX();
    return;
}

void handle_logout()
{
    ESP_LOGI(TAG, "Handle logout");
    return server.requestAuthentication(DIGEST_AUTH, www_realm);
}

bool helperResetDoor(const std::string &key, const char *value, configSetting *action)
{
    reset_door();
    return true;
}

bool helperGarageLightOn(const std::string &key, const char *value, configSetting *action)
{
    switch (atoi(value))
    {
    case 1:
        set_light(true);
        break;
    default:
        set_light(false);
        break;
    }
    return true;
}

bool helperGarageDoorState(const std::string &key, const char *value, configSetting *action)
{
    // starts with "p"? (for partial open)
    if (!strncmp(value, "p", 1))
    {
        int openTimePercent = 0;
        // got a value
        if (strlen(value) > 1)
        {
            openTimePercent = atoi(++value);
        }
        open_door_partial(openTimePercent);
    }
    else
    {
        switch (atoi(value))
        {
        case 2:
            stop_door();
            break;
        case 1:
            open_door();
            break;
        default:
            close_door();
            break;
        }
    }
    return true;
}

bool helperGarageLockState(const std::string &key, const char *value, configSetting *action)
{
    switch (atoi(value))
    {
    case 1:
        set_lock(1);
        break;
    default:
        set_lock(0);
        break;
    }
    return true;
}

bool helperCredentials(const std::string &key, const char *value, configSetting *action)
{
#define PTR1 ((const char *)1)
    const char *newUsername = strstr(value, "username");
    const char *newCredentials = strstr(value, "credentials");
    const char *newPassword = strstr(value, "password");
    if (!(newUsername && newCredentials && newPassword))
        return false;

    // JSON string passed in.
    // Very basic parsing, not using library functions to save memory
    // find the colon after the key string
    newUsername = strchr(newUsername, ':') + 1;
    newCredentials = strchr(newCredentials, ':') + 1;
    newPassword = strchr(newPassword, ':') + 1;
    // check that none of the strchr() calls failed.
    if ((newUsername == PTR1) || (newCredentials == PTR1) || (newPassword == PTR1))
        return false;
    // for strings find the double quote
    newUsername = strchr(newUsername, '"') + 1;
    newCredentials = strchr(newCredentials, '"') + 1;
    newPassword = strchr(newPassword, '"') + 1;
    // Again check that none of the strchr() calls failed.
    if ((newUsername == PTR1) || (newCredentials == PTR1) || (newPassword == PTR1))
        return false;
    // null terminate the strings (at closing quote).
    // We are trusting that if the first quote was found, the second quote will be found as well (so strchr will not return NULL)
    *strchr(newUsername, '"') = (char)0;
    *strchr(newCredentials, '"') = (char)0;
    *strchr(newPassword, '"') = (char)0;
    // save values...
    ESP_LOGI(TAG, "Set credentials for user: %s", newUsername);
    userConfig->set(cfg_wwwUsername, newUsername);
    userConfig->set(cfg_wwwCredentials, newCredentials);
#ifndef ESP8266
    // We only need to save password (distinct from credentials) on ESP32
    write_door_str(nvram_ratgdo_pw, newPassword);
#endif
    ESP8266_SAVE_CONFIG();
    return true;
}

bool helperUpdateUnderway(const std::string &key, const char *value, configSetting *action)
{
    firmwareSize = 0;
    firmwareUpdateSub = NULL;
    const char *md5 = strstr(value, "md5");
    const char *size = strstr(value, "size");
    const char *uuid = strstr(value, "uuid");

    if (!(md5 && size && uuid))
        return false;

    // JSON string of passed in.
    // Very basic parsing, not using library functions to save memory
    // find the colon after the key string
    md5 = strchr(md5, ':') + 1;
    size = strchr(size, ':') + 1;
    uuid = strchr(uuid, ':') + 1;
    // check that none of the strchr() calls failed.
    if ((md5 == PTR1) || (size == PTR1) || (uuid == PTR1))
        return false;
    // for strings find the double quote
    md5 = strchr(md5, '"') + 1;
    uuid = strchr(uuid, '"') + 1;
    // again, check that none of the strchr() calls failed.
    if ((md5 == PTR1) || (uuid == PTR1))
        return false;
    // null terminate the strings (at closing quote).
    // We are trusting that if the first quote was found, the second quote will be found as well (so strchr will not return NULL)
    *strchr(md5, '"') = (char)0;
    *strchr(uuid, '"') = (char)0;
    // ESP_LOGI(TAG,"MD5: %s, UUID: %s, Size: %d", md5, uuid, atoi(size));
    // save values...
    strlcpy(firmwareMD5, md5, sizeof(firmwareMD5));
    firmwareSize = (size_t)atoi(size);
    SSELock lock;
    for (uint32_t channel = 0; channel < SSE_MAX_CHANNELS; channel++)
    {
        if (subscription[channel].SSEconnected && subscription[channel].clientUUID == uuid && subscription[channel].client.connected())
        {
            firmwareUpdateSub = &subscription[channel];
            break;
        }
    }
    return true;
}

bool helperFactoryReset(const std::string &key, const char *value, configSetting *action)
{
#ifdef ESP8266
    userConfig->erase();
    reset_door();
    WiFi.disconnect();
    ESP.eraseConfig();
    sync_and_restart();
#else
    ESP_LOGI(TAG, "System boot time: %s", timeString(lastRebootAt));
    ESP_LOGI(TAG, "Factory reset at: %s", timeString());
    erase_door_data();
    reset_door();
    homeSpan.processSerialCommand("F");
#endif
    return true;
}

void factoryReset()
{
    helperFactoryReset("", "", nullptr);
}

#ifdef RATGDO32_DISCO
bool helperAssistLaser(const std::string &key, const char *value, configSetting *action)
{
    switch (atoi(value))
    {
    case 1:
        laser.on();
        break;
    default:
        laser.off();
        break;
    }
    return true;
}
#endif

#ifdef RATGDO_ENCODER
bool helperResetEncoderCal(const std::string &key, const char *value, configSetting *action)
{
    reset_encoder_cal();
    return true;
}
#endif

// Built-in handlers that do not set a configuration value, or if they do they set multiple values.
// {key, reboot, wifiChanged, value, fn_to_call}
static configSetting setGDOhandlers[] PROGMEM = {
    {"resetDoor", true, false, 0, helperResetDoor},
    {"garageLightOn", false, false, 0, helperGarageLightOn},
    {"garageDoorState", false, false, 0, helperGarageDoorState},
    {"garageLockState", false, false, 0, helperGarageLockState},
    {"credentials", false, false, 0, helperCredentials}, // parse out wwwUsername and credentials
    {"updateUnderway", false, false, 0, helperUpdateUnderway},
    {"factoryReset", true, false, 0, helperFactoryReset},
#ifdef RATGDO32_DISCO
    {"assistLaser", false, false, 0, helperAssistLaser},
#endif
#ifdef RATGDO_ENCODER
    {"resetEncoderCal", false, false, 0, helperResetEncoderCal},
#endif
};
static const size_t nGDOhandlers = sizeof(setGDOhandlers) / sizeof(setGDOhandlers[0]);

configSetting *findGDOhandler(const char *key)
{
    // Keeping things simple with a linear search, since the number of gdoHandlers is small and
    // the array cannot be assumed to be sorted. We are avoiding C++ std::map to reduce memory use.
    configSetting *p = setGDOhandlers;
    for (size_t i = 0; i < nGDOhandlers; ++i, ++p)
    {
        if (strcmp_P(key, p->key) == 0)
        {
            return p;
        }
    }
    return nullptr;
};

void handle_setgdo()
{
    bool reboot = false;
    bool error = false;
    bool wifiChanged = false;
    bool saveSettings = false;

    if (!((server.args() == 1) && (server.argName(0) == cfg_timeZone)))
    {
        // We will allow setting of time zone without authentication
        if (!requestAuthenticated())
            return;
    }

    // Loop over all the GDO settings passed in...
    for (int i = 0; i < server.args(); i++)
    {
        std::string key(server.argName(i).c_str());
        std::string value(server.arg(i).c_str());
        configSetting *setting;
        if (nullptr != (setting = findGDOhandler(key.c_str())))
        {
            if (key == "credentials")
                ESP_LOGI(TAG, "Call SetGDO handler for Key: %s", key.c_str());
            else
                ESP_LOGI(TAG, "Call SetGDO handler for Key: %s, Value: %s", key.c_str(), value.c_str());
            if (setting->fn)
            {
                error = error || !setting->fn(key, value.c_str(), const_cast<configSetting *>(setting));
            }
            reboot = reboot || setting->reboot;
            wifiChanged = wifiChanged || setting->wifiChanged;
        }
        else if (nullptr != (setting = userConfig->getDetail(key)))
        {
            ESP_LOGI(TAG, "Set configuration for Key: %s, Value: %s", key.c_str(), value.c_str());
            if (setting->fn)
            {
                // Value will be set within called function
                error = error || !setting->fn(key, value.c_str(), const_cast<configSetting *>(setting));
            }
            else
            {
                // No function to call, set value directly.
                userConfig->set(key, value.c_str());
            }
            reboot = reboot || setting->reboot;
            wifiChanged = wifiChanged || setting->wifiChanged;
            saveSettings = true;
        }
        else
        {
            ESP_LOGW(TAG, "Invalid Key: %s, Value: %s (F)", key.c_str(), value.c_str());
            error = true;
        }
        YIELD(); // Yield while looping over all received settings, just-in-case!
        if (error)
            break;
    }

    ESP_LOGV(TAG, "SetGDO Complete");

    if (error)
    {
        // Simple error handling...
        ESP_LOGE(TAG, "Sending %s, for: %s", response400invalid, server.uri().c_str());
        server.send_P(400, type_txt, response400invalid);
        return;
    }

    if (saveSettings)
    {
        userConfig->set(cfg_wifiChanged, wifiChanged);
        ESP8266_SAVE_CONFIG();
    }
    if (reboot)
    {
        // Some settings require reboot to take effect
        server.send_P(200, type_html, PSTR("<p>Success. Reboot.</p>"));
        // Allow time to process send() before terminating web server...
        delay(500);
        server.stop();
        sync_and_restart();
    }
    else
    {
        server.send_P(200, type_html, PSTR("<p>Success.</p>"));
    }
    return;
}

void removeSSEsubscription(SSESubscription *s)
{
    if (s->clientIP == IPAddress(INADDR_NONE))
        return; // Already removed
    if (subscriptionCount > 0)
        subscriptionCount--; // Prevent negative count
    s->heartbeatTimer.detach();
    ESP_LOGD(TAG, "Remove SSE subscription. Total subscribed: %d", subscriptionCount);
    s->client.stop();
    s->clientIP = INADDR_NONE;
    s->clientUUID.clear();
    s->SSEconnected = false;
}

void SSEheartbeat(SSESubscription *s)
{
    if (!s)
        return;

    if (!(s->clientIP))
        return;

    if (!(s->SSEconnected))
    {
        if (s->SSEfailCount++ >= 5)
        {
            // 5 heartbeats have failed... assume client will not connect
            // and free up the slot
            ESP_LOGD(TAG, "Client %s (%s) >5 heartbeat fails, remove SSE subscription", s->clientIP.toString().c_str(), s->clientUUID.c_str());
            removeSSEsubscription(s);
        }
        else
        {
            ESP_LOGE(TAG, "Client %s (%s) not yet listening for SSE", s->clientIP.toString().c_str(), s->clientUUID.c_str());
        }
        return;
    }

    if (s->client.connected())
    {
        static int8_t lastRSSI = 0;
        static char *json = status_json;
        bool includeSensitive = !protectSensitive || isAuthenticated();

        JSON_START(json);
        JSON_ADD_INT(status_upTime, _millis());
        JSON_ADD_INT(status_freeHeap, free_heap);
        JSON_ADD_INT(status_minHeap, min_heap);
#ifndef ESP8266
        JSON_ADD_INT(status_maxAllocHeap, max_alloc_heap);
        JSON_ADD_INT(status_minStack, static_cast<uint32_t>(uxTaskGetStackHighWaterMark(nullptr)));
        if (homespanTask != nullptr)
        {
            JSON_ADD_INT(status_minHomeSpanStack, static_cast<uint32_t>(uxTaskGetStackHighWaterMark(homespanTask)));
        }
#else
        JSON_ADD_INT(status_minStack, ESP.getFreeContStack());
#endif
#ifdef RATGDO32_DISCO
        static int32_t lastVehicleDistance = 0;
        if (garage_door.has_distance_sensor && (lastVehicleDistance != vehicleDistance))
        {
            lastVehicleDistance = vehicleDistance;
            JSON_ADD_INT(status_vehicleDist, includeSensitive ? (uint32_t)vehicleDistance : 0);
        }
#endif
        if (lastRSSI != WiFi.RSSI())
        {
            lastRSSI = WiFi.RSSI();
            JSON_ADD_STR(status_wifiRSSI, (std::to_string(lastRSSI) + " dBm, Channel " + std::to_string(WiFi.channel())).c_str());
        }
#ifdef ESP8266
        static int lastClientCount = 0;
        if (arduino_homekit_get_running_server() && arduino_homekit_get_running_server()->nfds != lastClientCount)
        {
            lastClientCount = arduino_homekit_get_running_server()->nfds;
            JSON_ADD_INT(status_clients, lastClientCount);
        }
#endif
        JSON_END();
        JSON_REMOVE_NL(json);
        sendSSEEvent(s->client, "message", json);
    }
    else
    {
        ESP_LOGD(TAG, "Client %s (%s) not listening (heartbeat), remove SSE subscription", s->clientIP.toString().c_str(), s->clientUUID.c_str());
        removeSSEsubscription(s);
    }
}

// Called from the main loop, and during a firmware upload, which runs inside
// a single handleClient() call.
static void sendSSEHeartbeats()
{
    for (uint32_t i = 0; i < SSE_MAX_CHANNELS; i++)
    {
        if (!subscription[i].heartbeatDue)
            continue;
        subscription[i].heartbeatDue = false;
        TAKE_MUTEX();
        {
            SSELock lock;
            SSEheartbeat(&subscription[i]);
        }
        GIVE_MUTEX();
        YIELD();
    }
}

void SSEHandler(uint32_t channel)
{
    if (server.args() != 1)
    {
        ESP_LOGE(TAG, "Sending %s, for: %s", response400missing, server.uri().c_str());
        server.send_P(400, type_txt, response400missing);
        return;
    }

    SSELock lock;
    SSESubscription &s = subscription[channel];
    if (server.arg(0).isEmpty() || s.clientUUID != server.arg(0))
    {
        ESP_LOGE(TAG, "Client %s (%s) tries to listen for SSE but not subscribed", server.client().remoteIP().toString().c_str(), server.arg(0).c_str());
        return handle_notfound();
    }
    s.client = server.client(); // capture SSE server client connection
    s.client.setNoDelay(true);
    s.client.setTimeout(CLIENT_WRITE_TIMEOUT);       // default is 5000ms which is way too long (Watchdog will fire)
    server.setContentLength(CONTENT_LENGTH_UNKNOWN); // the payload can go on forever
    server.sendContent_P(PSTR("HTTP/1.1 200 OK\nContent-Type: text/event-stream;\nConnection: keep-alive\nCache-Control: no-cache\nAccess-Control-Allow-Origin: *\n\n"));
    s.SSEconnected = true;
    s.SSEfailCount = 0;
    if (s.heartbeatInterval)
    {
        // Runs on the timer task, so only flag it for sendSSEHeartbeats().
        s.heartbeatTimer.attach_ms(s.heartbeatInterval * 1000, [&s]
                                   { s.heartbeatDue = true; });
    }
    ESP_LOGD(TAG, "Client %s (%s) listening for SSE events on channel %d", s.client.remoteIP().toString().c_str(), s.clientUUID.c_str(), channel);
}

void handle_subscribe()
{
    SSELock lock;
    uint32_t channel;
    IPAddress clientIP = server.client().remoteIP(); // get IP address of client
    std::string SSEurl = restEvents;

    if (subscriptionCount == SSE_MAX_CHANNELS)
    {
        ESP_LOGE(TAG, "Client %s SSE Subscription declined, subscription count: %d", clientIP.toString().c_str(), subscriptionCount);
        for (channel = 0; channel < SSE_MAX_CHANNELS; channel++)
        {
            ESP_LOGD(TAG, "Client %d: %s at %s", channel, subscription[channel].clientUUID.c_str(), subscription[channel].clientIP.toString().c_str());
        }
        return handle_notfound(); // We ran out of channels
    }

    if (clientIP == INADDR_NONE)
    {
        ESP_LOGE(TAG, "Sending %s, for: %s as clientIP missing", response400invalid, server.uri().c_str());
        server.send_P(400, type_txt, response400invalid);
        return;
    }

    // check we were passed at least one argument
    if (server.args() < 1)
    {
        ESP_LOGE(TAG, "Sending %s, for: %s", response400missing, server.uri().c_str());
        server.send_P(400, type_txt, response400missing);
        return;
    }

    // find the UUID and whether client wants to receive log messages and setting a heartbeat interval time
    int id = 0;
    bool logViewer = false;
    int heartbeatIntervalArgIdx = -1;
    for (int i = 0; i < server.args(); i++)
    {
        if (server.argName(i).equals("id"))
            id = i;
        else if (server.argName(i).equals("log"))
            logViewer = true;
        else if (server.argName(i).equals("heartbeat"))
            heartbeatIntervalArgIdx = i;
    }
    if (server.arg(id).isEmpty())
    {
        ESP_LOGE(TAG, "Sending %s, for: %s", response400missing, server.uri().c_str());
        server.send_P(400, type_txt, response400missing);
        return;
    }

    // check if we already have a subscription for this UUID
    bool foundExisting = false;
    for (channel = 0; channel < SSE_MAX_CHANNELS; channel++)
    {
        if (subscription[channel].clientUUID == server.arg(id))
        {
            if (subscription[channel].SSEconnected)
            {
                // Already connected.  We need to close it down as client will be reconnecting
                ESP_LOGD(TAG, "Client %s (%s) already connected on channel %d, remove SSE subscription", clientIP.toString().c_str(), server.arg(id).c_str(), channel);
                removeSSEsubscription(&subscription[channel]);
                break; // without setting foundExisting... so we create new instance.
            }
            else
            {
                // Subscribed but not connected yet, so nothing to close down.
                ESP_LOGD(TAG, "Client %s (%s) already subscribed for SSE but not connected on channel %d", clientIP.toString().c_str(), server.arg(id).c_str(), channel);
            }
            foundExisting = true;
            break;
        }
    }

    if (!foundExisting)
    {
        // Need to allocate a new slot
        for (channel = 0; channel < SSE_MAX_CHANNELS; channel++)
            if (subscription[channel].clientIP == IPAddress(INADDR_NONE))
                break;
    }

    // Check if we found a free slot
    if (channel >= SSE_MAX_CHANNELS)
    {
        ESP_LOGE(TAG, "SSE subscription failed - no free slots available");
        server.send(503, type_txt, "No free subscription slots available");
        return;
    }

    // Validate client before assignment
    WiFiClient client = server.client();
    if (!client || !client.connected())
    {
        ESP_LOGE(TAG, "Invalid client for SSE subscription");
        server.send(400, type_txt, "Invalid client connection");
        return;
    }

    if (logViewer)
    {
        ESP_LOGD(TAG, "Require authentication when subscribing to log messages");
        if (!requestAuthenticated())
            return;
    }

    // validate optional heartbeat interval
    uint32_t heartbeatInterval = 1; // default
    if (heartbeatIntervalArgIdx >= 0)
    {
        int hbi = server.arg(heartbeatIntervalArgIdx).toInt();
        // in range of 0 (no heartbeat) to 60 seconds
        if (hbi < 0 || hbi > 60)
        {
            ESP_LOGE(TAG, "Invalid heartbeat interval (0 - 60) for SSE subscription");
            server.send(400, type_txt, "Invalid heartbeat interval (0 - 60)");
            return;
        }
        else
        {
            // set to validated interval
            heartbeatInterval = (uint32_t)hbi;
        }
    }

    // Count only after the slot is validated and about to be assigned
    if (!foundExisting)
        subscriptionCount++;

    // Safe assignment with validation
    subscription[channel].clientIP = clientIP;
    subscription[channel].client = client;
    subscription[channel].heartbeatTimer = Ticker();
    subscription[channel].heartbeatDue = false;
    subscription[channel].SSEconnected = false;
    subscription[channel].SSEfailCount = 0;
    subscription[channel].clientUUID = server.arg(id);
    subscription[channel].logViewer = logViewer;
    subscription[channel].heartbeatInterval = heartbeatInterval;

    SSEurl += std::to_string(channel);
    ESP_LOGD(TAG, "Client %s (%s) SSE subscription: %s, Total: %d, Heartbeat: %d, Log: %d", clientIP.toString().c_str(), server.arg(id).c_str(), SSEurl.c_str(), subscriptionCount, heartbeatInterval, (int)logViewer);
    server.sendHeader(F("Cache-Control"), F("no-cache, no-store"));
    server.send_P(200, type_txt, SSEurl.c_str());
}

void handle_crashlog()
{
    if (!requestAuthenticated())
        return;
    server.client().print(response200);
    ratgdoLogger->printCrashLog(server.client());
}

void handle_showlog()
{
    if (!requestAuthenticated())
        return;
    server.client().print(response200);
    ratgdoLogger->printMessageLog(server.client());
}

void handle_showrebootlog()
{
    if (!requestAuthenticated())
        return;
    server.client().print(response200);
#ifdef ESP8266
    File file = LittleFS.open(REBOOT_LOG_MSG_FILE, "r");
    ratgdoLogger->printSavedLog(file, server.client());
    file.close();
#else
    ratgdoLogger->printSavedLog(server.client());
#endif
}

void handle_clearcrashlog()
{
    if (!requestAuthenticated())
        return;
    ESP_LOGI(TAG, "Clear saved crash log");
    ratgdoLogger->clearCrashLog();
    server.send_P(200, type_txt, PSTR("Crash log cleared\n"));
}

void handle_healthcheck()
{
    server.send(200, type_txt, "OK");
}

#ifdef CRASH_DEBUG
void handle_crash_oom()
{
    ESP_LOGI(TAG, "Attempting to use up all memory");
    server.send_P(200, type_txt, PSTR("Attempting to use up all memory\n"));
    delay(1000);
    for (int i = 0; i < 30; i++)
    {
        ESP_LOGI(TAG, "malloc(1024)");
        crashptr = malloc(1024);
    }
}

void handle_forcecrash()
{
    ESP_LOGI(TAG, "Attempting to null ptr deref");
    server.send_P(200, type_txt, PSTR("Attempting to null ptr deref\n"));
    delay(1000);
    ESP_LOGI(TAG, "Result: %s", test_str);
}
#endif // CRASH_DEBUG

void SSEBroadcastState(const char *data, BroadcastType type)
{
    if (!web_setup_done)
        return;

    // Flash LED to signal activity
    // led.flash(FLASH_MS);

    // if nothing subscribed, then return
    if (subscriptionCount == 0)
        return;

    // A log line can come from any task, and the logger holds its own lock,
    // so it never waits. It is skipped in the log viewer if SSE is busy.
    SSELock lock(type != LOG_MESSAGE);
    if (!lock)
        return;

    for (uint32_t i = 0; i < SSE_MAX_CHANNELS; i++)
    {
#ifdef ESP8266
        YIELD(); // yield between each SSE client (ESP8266 writes can wait)
#endif
        if (subscription[i].SSEconnected)
        {
            if (subscription[i].client.connected())
            {
                if (type == LOG_MESSAGE)
                {
                    if (subscription[i].logViewer)
                        sendSSEEvent(subscription[i].client, "logger", data, true);
                }
                else if (type == RATGDO_STATUS)
                {
                    ESP_LOGV(TAG, "Client %s (%s) send status SSE on channel %d, data: %s",
                             IPAddress(subscription[i].clientIP).toString().c_str(),
                             subscription[i].clientUUID.c_str(), i, data);
                    sendSSEEvent(subscription[i].client, "message", data, subscription[i].logViewer);
                }
            }
            else
            {
                // Client connection has gone.  Remove from our subscribed client list
                ESP_LOGD(TAG, "Client %s (%s) not listening (broadcast), remove SSE subscription", subscription[i].clientIP.toString().c_str(), subscription[i].clientUUID.c_str());
                removeSSEsubscription(&subscription[i]);
            }
        }
    }
    YIELD();
}

// Implement our own firmware update so can enforce MD5 check.
// Based on HTTPUpdateServer
void _setUpdaterError()
{
    StreamString str;
    Update.printError(str);
    _updaterError = str.c_str();
    ESP_LOGE(TAG, "Update error: %s", str.c_str());
}

void handle_update()
{
    bool verify = !strcmp(server.arg("action").c_str(), "verify");

    server.sendHeader(F("Access-Control-Allow-Headers"), "*");
    server.sendHeader(F("Access-Control-Allow-Origin"), "*");
    if (!requestAuthenticated())
        return;

    server.client().setNoDelay(true);
    if (!verify && Update.hasError())
    {
        // Error logged in _setUpdaterError
#ifdef ESP8266
        eboot_command_clear();
#else
        // TODO how to handle firmware upload failure on ESP32?
#endif
        firmwareUpdateSub = NULL;
        ESP_LOGE(TAG, "Firmware upload error. Aborting update, not rebooting");
        server.send(400, type_txt, _updaterError.c_str());
        return;
    }

    if (server.args() > 0)
    {
        firmwareUpdateSub = NULL;
        // The client normally requests reboot after this response. A bounded
        // fallback also restores services if that client disappears.
        server.send_P(200, type_txt, PSTR("Upload Success.\n"));
    }
    else
    {
        // Legacy... no query string args, so automatically reboot...
        server.send_P(200, type_txt, PSTR("Upload Success. Rebooting...\n"));
        // Allow time to process send() before terminating web server...
        delay(500);
        server.stop();
        sync_and_restart();
    }
}

void handle_firmware_upload()
{
    // handler for the file upload, gets the sketch bytes, and writes
    // them through the Update object
    static size_t uploadProgress;
    static uint32_t nextPrintPercent;
    HTTPUpload &upload = server.upload();
    static bool verify = false;
    static size_t size = 0;
#ifdef ESP32
    // Use the same mutex as homeSpanPAUSE, retaining it across upload callbacks.
    static std::shared_lock<std::shared_mutex> homekitUpdateLock(homeSpan.getMutex(), std::defer_lock);
#endif

    if (upload.status == UPLOAD_FILE_WRITE)
        sendSSEHeartbeats(); // web_loop() doesn't run until the upload ends

    if (upload.status == UPLOAD_FILE_START)
    {
        _updaterError.clear();
        _authenticatedUpdate = !userConfig->getPasswordRequired() || requestAuthenticated();
        if (!_authenticatedUpdate)
        {
            ESP_LOGE(TAG, "Unauthenticated Update");
            return;
        }
        // Never reboot in the middle of a transfer/verification. Keep an
        // existing recovery deadline armed until a terminal callback, so a
        // rejected retry cannot permanently cancel recovery.
        ESP_LOGI(TAG, "Update: %s", upload.filename.c_str());
        verify = !strcmp(server.arg("action").c_str(), "verify");
        size = atoi(server.arg("size").c_str());

        // We are updating.  If size and MD5 provided, save them
        firmwareSize = size;
        // On ESP32 arg() returns a temporary String, so copy before it is destroyed.
        if (server.arg("md5").length() > 0)
            strlcpy(firmwareMD5, server.arg("md5").c_str(), sizeof(firmwareMD5));

        uint32_t maxSketchSpace = (ESP.getFreeSketchSpace() - 0x1000) & 0xFFFFF000;
        otaUploadActive = true;
        ESP_LOGI(TAG, "Available space for upload: %lu", maxSketchSpace);
        ESP_LOGI(TAG, "Firmware size: %s", (firmwareSize > 0) ? std::to_string(firmwareSize).c_str() : "Unknown");
        ESP_LOGI(TAG, "Flash chip speed %d MHz", ESP.getFlashChipSpeed() / 1000000);
        // struct eboot_command ebootCmd;
        // eboot_command_read(&ebootCmd);
        // ESP_LOGI(TAG, "eboot_command: 0x%08X 0x%08X [0x%08X 0x%08X 0x%08X (%d)]", ebootCmd.magic, ebootCmd.action, ebootCmd.args[0], ebootCmd.args[1], ebootCmd.args[2], ebootCmd.args[2]);
        if (firmwareSize > maxSketchSpace)
        {
            ESP_LOGE(TAG, "Firmware size is larger than available OTA upload space");
            // If we detect this error then we will not shut down all our services, because upload will fail.
            // Failure is detected on first call to Update.write() where it will set UPDATE_ERROR_SPACE.
            // This is passed back to the client with a http 400 error and the string "Not Enough Space"
        }
        else if (!verify)
        {
#ifdef ESP32
            // Pause at HomeSpan's own polling boundary; retain the task and its locks.
            if (!homekitUpdateLock.owns_lock())
                homekitUpdateLock.lock();
#endif
            // Close services so we don't have to handle network traffic during update
            // Only if not verifying as either will have been shutdown on immediately prior upload, or we
            // just want to verify without disrupting operation of the HomeKit service.
            ESP_LOGI(TAG, "Shutdown HomeKit and GDO communications");

            otaServicesStopped = true;

            // Service loop has things like reboot after X days, homekit notifications, etc. that we don't want during OTA
            suspend_service_loop = true;
#ifdef RATGDO32_DISCO
            // Ignore vehicle distance sensor
            vehicle_setup_done = false;
#endif
            shutdown_comms();
#ifdef ESP8266
            // Shutdown HomeKit
            homekit_setup_done = false;
            arduino_homekit_close();
#endif
        }

        if (!verify && !Update.begin((firmwareSize > 0) ? firmwareSize : maxSketchSpace, U_FLASH))
        {
            _setUpdaterError();
        }
        else if (strlen(firmwareMD5) > 0)
        {
            // uncomment for testing...
            // char firmwareMD5[] = "675cbfa11d83a792293fdc3beb199cXX";
            ESP_LOGI(TAG, "Expected MD5: %s", firmwareMD5);
            Update.setMD5(firmwareMD5);
            if (firmwareSize > 0)
            {
                uploadProgress = 0;
                nextPrintPercent = 5;
                ESP_LOGI(TAG, "%s progress: 00", verify ? "Verify" : "Update");
            }
        }
    }
    else if (_authenticatedUpdate && upload.status == UPLOAD_FILE_WRITE && !_updaterError.length())
    {
        // Progress dot dot dot
        Serial.print(".");
        if (firmwareSize > 0)
        {
            uploadProgress += upload.currentSize;
            uint32_t uploadPercent = (uploadProgress * 100) / firmwareSize;
            if (uploadPercent >= nextPrintPercent)
            {
                Serial.print("\n"); // newline after the dot dot dots
                ESP_LOGI(TAG, "%s progress: %d", verify ? "Verify" : "Update", uploadPercent);
                nextPrintPercent += 5;
                // Report percentage to browser client if it is listening
                TAKE_MUTEX();
                {
                    SSELock lock;
                    if (firmwareUpdateSub && firmwareUpdateSub->client.connected())
                    {
                        static char *json = status_json;
                        JSON_START(json);
                        JSON_ADD_INT(status_uploadPercent, uploadPercent);
                        JSON_END();
                        JSON_REMOVE_NL(json);
                        sendSSEEvent(firmwareUpdateSub->client, "uploadStatus", json);
                    }
                }
                GIVE_MUTEX();
            }
        }
        if (!verify)
        {
            // Don't write if verifying... we will just check MD5 of the flash at the end.
            if (Update.write(upload.buf, upload.currentSize) != upload.currentSize)
                _setUpdaterError();
        }
    }
    else if (_authenticatedUpdate && upload.status == UPLOAD_FILE_END && !_updaterError.length())
    {
        Serial.print("\n"); // newline after last of the dot dot dots
        if (!verify)
        {
            if (Update.end(true))
            {
                ESP_LOGI(TAG, "Upload size: %zu", upload.totalSize);
            }
            else
            {
                _setUpdaterError();
            }
            firmwareUpdateSub = NULL;
        }
    }
    else if (_authenticatedUpdate && upload.status == UPLOAD_FILE_ABORTED)
    {
        if (!verify)
            Update.end();
        ESP_LOGI(TAG, "%s was aborted", verify ? "Verify" : "Update");
        firmwareUpdateSub = NULL;
    }
#ifdef ESP32
    // Release polling after success, write/authentication errors, or disconnect.
    if ((upload.status == UPLOAD_FILE_END || upload.status == UPLOAD_FILE_ABORTED) &&
        homekitUpdateLock.owns_lock())
        homekitUpdateLock.unlock();
#endif
    if (upload.status == UPLOAD_FILE_END || upload.status == UPLOAD_FILE_ABORTED)
    {
        otaUploadActive = false;
        if (_authenticatedUpdate && otaServicesStopped)
        {
            const bool failed = upload.status == UPLOAD_FILE_ABORTED || _updaterError.length();
            otaRecoveryStart = _millis();
            otaRecoveryDelay = failed ? OTA_FAILURE_RESTART_MS : OTA_STAGED_RESTART_MS;
            otaRecoveryPending = true;
        }
    }
}
