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
 * Thomas Hagan...     https://github.com/tlhagan
 * Brandon Matthews... https://github.com/thenewwazoo
 * Jonathan Stroud...  https://github.com/jgstroud
 *
 */

#ifdef ESP8266
#include <arduino_homekit_server.h>
#include <ESP8266WiFi.h>
#endif // ESP8266

// RATGDO project includes
#include "ratgdo.h"
#include "config.h"
#include "comms.h"
#include "homekit.h"
#include "web.h"
#include "softAP.h"
#include "led.h"
#include "provision.h"

#ifdef RATGDO32_DISCO
#include "vehicle.h"
#endif
#ifdef USE_GDOLIB
#include "gdo.h"
#else
#include "drycontact.h"
#endif

// Logger tag
static const char *TAG = "ratgdo-homekit";
char qrPayload[21];
bool homekit_setup_done = false;

#ifdef ESP8266
// Forward-declare setters used by characteristics
homekit_value_t current_door_state_get();
homekit_value_t target_door_state_get();
void target_door_state_set(const homekit_value_t new_value);
homekit_value_t obstruction_detected_get();
homekit_value_t current_lock_state_get();
homekit_value_t target_lock_state_get();
void target_lock_state_set(const homekit_value_t new_value);
homekit_value_t light_state_get();
void light_state_set(const homekit_value_t value);

#else // not ESP8266

static bool rebooting = false;
static bool isPaired = false;
TaskHandle_t homespanTask = nullptr;
const uint32_t HOMESPAN_STACK_SIZE = (1024 * 12);

#endif // ESP8266

#ifdef CRASH_DEBUG
extern void delayFnCall(uint32_t ms, void (*callback)());
void testDelayFn(const char *buf)
{
    delayFnCall(5000, (void (*)())NULL);
}
#endif // CRASH_DEBUG

/****************************************************************************
 * Convert a decimal number to base62 (so can use A-Za-z0-9 to represent it.
 */
char *toBase62(char *base62, size_t len, uint32_t base10)
{
    static const char base62Chars[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    size_t i = 0;
    // Will pad with zeros until base62 buffer filled (to len)
    while ((base10 > 0) || (i < len - 1))
    {
        base62[i++] = base62Chars[base10 % 62];
        base10 /= 62;
    }
    // null terminate
    base62[i] = 0;
    // Now reverse order of the string;
    char *str = base62;
    char *end = str + strlen(str) - 1;
    while (str < end)
    {
        *str ^= *end;
        *end ^= *str;
        *str ^= *end;
        str++;
        end--;
    }
    return base62;
}

#ifdef ESP8266
/****************************************************************************
 * On ESP8266 we use the Arduino HomeKit library.  On ESP32 we use HomeSpan library
 * This requires completely separate initialization and runtime handling.
 *
 * If making a change to any of the common functions, be sure to check whether
 * the change is required in both implementations.
 */

void homekit_event(homekit_event_t event)
{
    static bool reset_comms = false;
    switch (event)
    {
    case homekit_event_t::HOMEKIT_EVENT_SERVER_INITIALIZED:
    {
        ESP_LOGI(TAG, "HomeKit Server Initialized");
        break;
    }
    case homekit_event_t::HOMEKIT_EVENT_CLIENT_CONNECTED:
    {
        if (!homekit_is_paired())
        {
            ESP_LOGI(TAG, "Client connected... not paired yet");
            // During pairing process suspend the GDO comms loop.  This improves reliability of pairing on ESP8266
            if (comms_setup_done)
            {
                ESP_LOGD(TAG, "Disable comms loop while pairing");
                comms_setup_done = false;
                reset_comms = true;
            }
            // comms loop will be enabled again on any other HomeKit event.
            return;
        }
        else
        {
            ESP_LOGI(TAG, "Client connected... paired");
        }
        break;
    }
    case homekit_event_t::HOMEKIT_EVENT_CLIENT_VERIFIED:
    {
        ESP_LOGI(TAG, "Client verified");
        break;
    }
    case homekit_event_t::HOMEKIT_EVENT_CLIENT_DISCONNECTED:
    {
        ESP_LOGI(TAG, "Client disconnected");
        break;
    }
    case homekit_event_t::HOMEKIT_EVENT_PAIRING_ADDED:
    {
        ESP_LOGI(TAG, "Pairing added");
        break;
    }
    case homekit_event_t::HOMEKIT_EVENT_PAIRING_REMOVED:
    {
        ESP_LOGI(TAG, "Pairing removed");
        break;
    }
    default:
    {
        ESP_LOGI(TAG, "Server unknown event: %d", event);
        break;
    }
    } // end switch
    if (reset_comms)
    {
        ESP_LOGD(TAG, "Re-enable comms loop");
        comms_setup_done = true;
        reset_comms = false;
    }
}

/****************************************************************************
 * Setup HomeKit, non-HomeSpan version.
 */
void setup_homekit()
{
    ESP_LOGI(TAG, "=== Starting HomeKit Server");
    String macAddress = WiFi.macAddress();
    snprintf_P(serial_number, SERIAL_NAME_SIZE, PSTR("%s"), macAddress.c_str());

    current_door_state.getter = current_door_state_get;
    target_door_state.getter = target_door_state_get;
    target_door_state.setter = target_door_state_set;
    obstruction_detected.getter = obstruction_detected_get;
    current_lock_state.getter = current_lock_state_get;
    target_lock_state.getter = target_lock_state_get;
    target_lock_state.setter = target_lock_state_set;
    light_state.getter = light_state_get;
    light_state.setter = light_state_set;

    // Generate a QR Code ID from our MAC address, which should create unique pairing QR codes
    // for each of multiple devices on a network... although we do have to clip to 4 characters,
    // so we loose ~2 most significant bits.
    uint8_t mac[WL_MAC_ADDR_LENGTH];
    WiFi.macAddress(mac);
    uint32_t uid = (mac[3] << 16) + (mac[4] << 8) + mac[5];
    static char HKpassword[] = "251-02-023"; // On Oct 25, 2023, Chamberlain announced they were disabling API
                                             // access for "unauthorized" third parties.
    static char setupID[6];
    toBase62(setupID, sizeof(setupID), uid); // always includes leading zeros
    // setupID will be string "0ABCD" plus null terminator.  We throw away the first char.
    ESP_LOGI(TAG, "HomeKit pairing QR Code ID: %s", &setupID[1]);
    // X-HM://0042WZMX3 + setupID... string is constant, precalculated from 25102023
    // and Category::GarageDoorOpeners in the HomeSpan version of setup code.
    strlcpy(qrPayload, "X-HM://0042WZMX3", sizeof(qrPayload));
    sprintf(&qrPayload[16], "%-4.4s", &setupID[1]);
    ESP_LOGI(TAG, "HomeKit QR setup payload: %s", qrPayload);
    config.password = HKpassword;
    config.setupId = &setupID[1];
    config.on_event = homekit_event;

    garage_door.has_motion_sensor = (bool)read_door_int(nvram_has_motion);
    bool show_motion = garage_door.has_motion_sensor || (userConfig->getMotionTriggers() != 0);
    if (!show_motion)
    {
        ESP_LOGI(TAG, "Motion Sensor not detected.  Disabling Service");
    }

    bool show_light = true;
    if (userConfig->getGDOSecurityType() == 3)
    {
        ESP_LOGI(TAG, "Dry contact does not support light control.  Disabling Service");
        show_light = false;
    }
    else if (!userConfig->getLightHomeKit())
    {
        ESP_LOGI(TAG, "Light HomeKit accessory disabled in settings.  Disabling Service");
        show_light = false;
    }

    // Rebuild the null-terminated service list in-place so that disabling one service does
    // not truncate the list and accidentally hide any enabled services that follow it.
    homekit_service_t **services = config.accessories[0]->services;
    homekit_service_t *light_service = services[2];
    homekit_service_t *motion_service = services[3];
    int index = 2; // services[0] (Accessory Information) and services[1] (Garage Door) are always present
    if (show_light)
    {
        services[index++] = light_service;
    }
    if (show_motion)
    {
        services[index++] = motion_service;
    }
    services[index] = NULL;

    arduino_homekit_setup(&config);
    homekit_setup_done = true;
}

void homekit_loop()
{
    if (!homekit_setup_done && !comms_status_done)
        return;

    arduino_homekit_loop();
}

homekit_value_t current_door_state_get()
{
    // We cannot sent an illegal value to HomeKit, subsititute with value in valid range
    GarageDoorCurrentState state = (garage_door.current_state == 0xFF) ? CURR_CLOSED : garage_door.current_state;
    ESP_LOGD(TAG, "Get current door state: %s", DOOR_STATE(state));
    return HOMEKIT_UINT8_CPP(state);
}

homekit_value_t target_door_state_get()
{
    // We cannot sent an illegal value to HomeKit, subsititute with value in valid range
    GarageDoorTargetState state = (garage_door.target_state == 0xFF) ? TGT_CLOSED : garage_door.target_state;
    ESP_LOGD(TAG, "Get target door state: %s", DOOR_STATE(state));
    return HOMEKIT_UINT8_CPP(state);
}

void target_door_state_set(const homekit_value_t value)
{
    ESP_LOGD(TAG, "Set door state: %s", DOOR_STATE(value.uint8_value));
    switch (value.uint8_value)
    {
    case TGT_OPEN:
        open_door();
        break;
    case TGT_CLOSED:
        close_door();
        break;
    default:
        ERROR("invalid target door state set requested: %d", value.uint8_value);
        break;
    }
}

homekit_value_t obstruction_detected_get()
{
    ESP_LOGD(TAG, "Get obstruction: %s", (garage_door.obstructed) ? "Obstructed" : "Clear");
    return HOMEKIT_BOOL_CPP(garage_door.obstructed);
}

homekit_value_t current_lock_state_get()
{
    // We cannot sent an illegal value to HomeKit, subsititute with value in valid range
    LockCurrentState state = (garage_door.current_lock == 0xFF) ? LockCurrentState::CURR_UNKNOWN : garage_door.current_lock;
    ESP_LOGD(TAG, "Get current lock state: %s", LOCK_STATE(state));
    return HOMEKIT_UINT8_CPP(state);
}

homekit_value_t target_lock_state_get()
{
    // We cannot sent an illegal value to HomeKit, subsititute with value in valid range
    LockTargetState state = (garage_door.target_lock == 0xFF) ? LockTargetState::TGT_UNLOCKED : garage_door.target_lock;
    ESP_LOGD(TAG, "Get target lock state: %s", LOCK_STATE(state));
    return HOMEKIT_UINT8_CPP(state);
}

void target_lock_state_set(const homekit_value_t value)
{
    ESP_LOGD(TAG, "Set lock state: %d", LOCK_STATE(value.uint8_value));
    set_lock(value.uint8_value);
}

homekit_value_t light_state_get()
{
    ESP_LOGD(TAG, "Get light state: %s", garage_door.light ? "On" : "Off");
    return HOMEKIT_BOOL_CPP(garage_door.light);
}

void light_state_set(const homekit_value_t value)
{
    ESP_LOGD(TAG, "Set light: %s", value.bool_value ? "On" : "Off");
    set_light(value.bool_value);
}

#else // not ESP8266, must be ESP32

/****************************************************************************
 * On ESP32 we use HomeSpan library, this requires completely separate
 * initialization and runtime handling.
 *
 * If making a change to any of the common functions, be sure to check whether
 * the change is required in both implementations.
 */

// Declare the HomeKit accessories
static DEV_GarageDoor *door;
static DEV_Light *light;
static DEV_Motion *motion;
static DEV_Motion *arriving;
static DEV_Motion *departing;
static DEV_Occupancy *vehicle;
static DEV_Light *assistLaser;
static DEV_Occupancy *roomOccupancy;
static DEV_Stop *stopDoor;
#ifdef RATGDO_ENCODER
static DEV_ManuallyOperated *manuallyOperatedSensor;
#endif

// Buffer to hold all IPv6 addresses as a single string
char ipv6_addresses[LWIP_IPV6_NUM_ADDRESSES * IP6ADDR_STRLEN_MAX] = {0};

/****************************************************************************
 * Callback functions, notify us of significant events
 */
void wifiBegin(const char *ssid, const char *pw)
{
    if (strEmptyOrSpaces(ssid))
    {
        ESP_LOGE(TAG, "ERROR: Invalid SSID value (%s) boot into soft access point mode", ssid);
        userConfig->set(cfg_softAPmode, true);
        ESP8266_SAVE_CONFIG();
        sync_and_restart();
        return;
    }

    ESP_LOGI(TAG, "Wifi begin for SSID: %s", ssid);
    WiFi.setSleep(WIFI_PS_NONE); // Improves performance, at cost of power consumption
    WiFi.hostname(const_cast<char *>(device_name_rfc1123));
    if (userConfig->getEnableIPv6())
    {
        // Enable IPv6 support
        WiFi.enableIPv6();
    }
    if (userConfig->getStaticIP())
    {
        IPAddress ip;
        IPAddress gw;
        IPAddress nm;
        IPAddress dns;
        if (ip.fromString(userConfig->getLocalIP()) &&
            gw.fromString(userConfig->getGatewayIP()) &&
            nm.fromString(userConfig->getSubnetMask()) &&
            dns.fromString(userConfig->getNameserverIP()))
        {
            ESP_LOGI(TAG, "Set static IP: %s, Mask: %s, Gateway: %s, DNS: %s",
                     ip.toString().c_str(), nm.toString().c_str(), gw.toString().c_str(), dns.toString().c_str());
            WiFi.config(ip, gw, nm, dns);
        }
        else
        {
            ESP_LOGI(TAG, "Failed to set static IP address, error parsing addresses");
        }
    }
    WiFi.begin(ssid, pw);

    // Setting power has to be after WiFi.begin()
    if (userConfig->getWifiPower() < 20)
    {
        // Only set WiFi power if set to less than the maximum
        // Our range is 1..20, ESP32 range is 8..84
        wifi_power_t wifiPower = (wifi_power_t)std::min(84, std::max(8, (int)(userConfig->getWifiPower() * 4)));
        if (WiFi.setTxPower(wifiPower))
        {
            ESP_LOGI(TAG, "Setting WiFi TX power to %d", wifiPower);
        }
        else
        {
            ESP_LOGW(TAG, "Failed to set user requested WiFi TX power");
        }
    }
    ESP_LOGI(TAG, "WiFi TX power: %d", (int)WiFi.getTxPower());
}

static void refresh_ipv4_config()
{
    if (rebooting || softAPmode)
        return;

    IPAddress localIP = WiFi.localIP();
    if (localIP == IPAddress(0, 0, 0, 0))
        return;

    userConfig->set(cfg_localIP, localIP.toString().c_str());
    userConfig->set(cfg_gatewayIP, WiFi.gatewayIP().toString().c_str());
    userConfig->set(cfg_subnetMask, WiFi.subnetMask().toString().c_str());

    // dnsIP() can return an IPv6 address from SLAAC. The UI stores IPv4 DNS;
    // leave its saved value alone until a nonzero IPv4 DNS address is present.
    IPAddress dnsIP = WiFi.dnsIP();
    if (dnsIP.type() == IPv4 && dnsIP != IPAddress(0, 0, 0, 0))
        userConfig->set(cfg_nameserverIP, dnsIP.toString().c_str());

    notify_new_ipv4_address();
}

void connectionCallback(int count)
{
    if (rebooting)
        return;

    ESP_LOGI(TAG, "WiFi established, count: %d, IP: %s, Mask: %s, Gateway: %s, DNS: %s",
             count,
             WiFi.localIP().toString().c_str(),
             WiFi.subnetMask().toString().c_str(),
             WiFi.gatewayIP().toString().c_str(),
             WiFi.dnsIP().toString().c_str());
    ESP_LOGI(TAG, "WiFi SSID %s at %ddBm on channel %d to access point %s", WiFi.SSID().c_str(), WiFi.RSSI(), WiFi.channel(), WiFi.BSSIDstr().c_str());

    if (softAPmode)
        return;

    refresh_ipv4_config();

    // With WiFi connected, we can now initialize the rest of our app.
#ifdef USE_GDOLIB
    // start communications with garage door opener
    // for some unknown reason we need to start GDOLIB comms from this callback and
    // not in our regular loop.
    setup_comms();
#endif
    wifi_got_ip = true;
}

void WiFiGotIP(WiFiEvent_t event, WiFiEventInfo_t info)
{
    if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP6)
    {
        // Got IPv6 address
        ESP_LOGI(TAG, "Received IPv6 Address: %s", IPAddress(IPv6, reinterpret_cast<uint8_t *>(info.got_ip6.ip6_info.ip.addr), info.got_ip6.ip6_info.ip.zone).toString(true).c_str());

        // Now build string of IPv6 addresses
        ipv6_addresses[0] = '\0'; // Clear the buffer
        if (userConfig->getEnableIPv6())
        {
            esp_ip6_addr_t if_ip6[LWIP_IPV6_NUM_ADDRESSES];
            int nIPv6 = esp_netif_get_all_preferred_ip6(WiFi.STA.netif(), if_ip6);
            ESP_LOGI(TAG, "Total IPv6 addresses: %d", nIPv6);

            for (int i = 0; i < nIPv6; i++)
            {
                String addrStr = IPAddress(IPv6, reinterpret_cast<uint8_t *>(if_ip6[i].addr), if_ip6[i].zone).toString();
                ESP_LOGI(TAG, "  %s", addrStr.c_str());
                // Append to buffer, separated by comma if not first
                if (i > 0)
                {
                    strlcat(ipv6_addresses, ",", sizeof(ipv6_addresses));
                }
                strlcat(ipv6_addresses, addrStr.c_str(), sizeof(ipv6_addresses));
            }
            notify_new_ipv6_address();
        }
    }
    else if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP)
    {
        // Got IPv4 address
        ESP_LOGI(TAG, "Received IPv4 Address: %s", IPAddress(info.got_ip.ip_info.ip.addr).toString().c_str());
        // The first connection callback may already have run for IPv6. Also
        // refresh on DHCP renewals, which do not establish a new connection.
        refresh_ipv4_config();
    }
    else
    {
        ESP_LOGI(TAG, "WiFi event: %s (unhandled)", WiFi.eventName(event));
    }
}

void statusCallback(HS_STATUS status)
{
    switch (status)
    {
    case HS_WIFI_NEEDED:
        ESP_LOGI(TAG, "Status: No WiFi Credentials, need to provision");
        break;
    case HS_WIFI_CONNECTING:
        ESP_LOGI(TAG, "Status: WiFi connecting");
        // Monitor IP address events, so we can show user IPv6 addresses
        WiFi.onEvent(WiFiGotIP, WiFiEvent_t::ARDUINO_EVENT_WIFI_STA_GOT_IP6);
        WiFi.onEvent(WiFiGotIP, WiFiEvent_t::ARDUINO_EVENT_WIFI_STA_GOT_IP);
        break;
    case HS_PAIRING_NEEDED:
        ESP_LOGI(TAG, "Status: Need to pair");
        isPaired = false;
        break;
    case HS_PAIRED:
        ESP_LOGI(TAG, "Status: Paired");
        isPaired = true;
        break;
    case HS_REBOOTING:
        rebooting = true;
        shutdown_comms();
        ESP_LOGI(TAG, "Status: Rebooting");
        break;
    case HS_FACTORY_RESET:
        ESP_LOGI(TAG, "Status: Factory Reset");
        break;
    case HS_WIFI_SCANNING:
        ESP_LOGI(TAG, "Status: WiFi Scanning");
        break;
    default:
        ESP_LOGI(TAG, "HomeSpan Status: %s", homeSpan.statusString(status));
        break;
    }
}

/****************************************************************************
 * Functions called from HomeSpan CLI that provide ratgdo specific
 * diagnostic info.  Used in setup_homekit()
 */

void printLogInfo(const char *buf)
{
    ratgdoLogger->printMessageLog(Serial);
}

void setLogLevel(const char *buf)
{
    long value = 0;
    char *p = const_cast<char *>(buf);
    while (*p)
    {
        if (isdigit(*p))
        {
            value = strtol(p, &p, 10);
        }
        else
        {
            p++;
        }
    }
    if (value >= 0 && value <= 5)
    {
        Serial.printf("Set log level to %d\n", value);
        userConfig->set(cfg_logLevel, (int)value);
        esp_log_level_set("*", (esp_log_level_t)userConfig->getLogLevel());
    }
    else
    {
        Serial.print("Invalid log level, value must be between 0(none) and 5(verbose)\n");
    }
}

void enableImprov(const char *buf)
{
    userConfig->set(cfg_homespanCLI, false);
    setup_improv();
}

#ifdef USE_GDOLIB
void testMoveDoor(const char *buf)
{
    long value = 0;
    char *p = const_cast<char *>(buf);
    while (*p)
    {
        if (isdigit(*p))
        {
            value = strtol(p, &p, 10);
        }
        else
        {
            p++;
        }
    }
    if (value >= 0 && value <= 100)
    {
        Serial.printf("Move door to: %d%\n", value);
        gdo_door_move_to_target(value * 100);
    }
    else
    {
        Serial.print("Invalid door postion, value must be between 0(open) and 100(closed)\n");
    }
}
#endif // USE_GDOLIB

/****************************************************************************
 * HomeKit accessory enable functions (with HomeSpan)
 */
void createMotionAccessories()
{

    // Exit if already setup
    if (motion)
        return;

    // Define the Motion Sensor accessory...
    new SpanAccessory(HOMEKIT_AID_MOTION);
    new DEV_Info("Motion");
    motion = new DEV_Motion("Motion");
}

#ifdef RATGDO32_DISCO
void enable_service_homekit_vehicle(bool enable)
{
    const bool allowOccupancy = enable && userConfig->getVehicleOccupancyHomeKit();
    const bool allowArriving = enable && userConfig->getVehicleArrivingHomeKit();
    const bool allowDeparting = enable && userConfig->getVehicleDepartingHomeKit();

    bool databaseChanged = false;

    auto ensureMotionSensor = [&](DEV_Motion *&sensor, uint16_t aid, const char *name, bool shouldExist)
    {
        if (shouldExist)
        {
            if (!sensor)
            {
                new SpanAccessory(aid);
                new DEV_Info(name);
                sensor = new DEV_Motion(name);
                databaseChanged = true;
            }
        }
        else if (sensor)
        {
            ESP_LOGI(TAG, "Deleting HomeKit Motion Sensor: %s", name);
            if (homeSpan.deleteAccessory(aid))
            {
                sensor = nullptr;
                databaseChanged = true;
            }
        }
    };

    auto ensureOccupancySensor = [&](DEV_Occupancy *&sensor, uint16_t aid, const char *name, bool shouldExist)
    {
        if (shouldExist)
        {
            if (!sensor)
            {
                new SpanAccessory(aid);
                new DEV_Info(name);
                sensor = new DEV_Occupancy();
                databaseChanged = true;
            }
        }
        else if (sensor)
        {
            ESP_LOGI(TAG, "Deleting HomeKit Occupancy Sensor: %s", name);
            if (homeSpan.deleteAccessory(aid))
            {
                sensor = nullptr;
                databaseChanged = true;
            }
        }
    };

    ensureMotionSensor(arriving, HOMEKIT_AID_ARRIVING, "Arriving", allowArriving);
    ensureMotionSensor(departing, HOMEKIT_AID_DEPARTING, "Departing", allowDeparting);
    ensureOccupancySensor(vehicle, HOMEKIT_AID_VEHICLE, "Vehicle", allowOccupancy);

    if (databaseChanged)
    {
        homeSpan.updateDatabase();
    }

    enable_service_homekit_laser(userConfig->getLaserEnabled() && userConfig->getLaserHomeKit());
}

bool enable_service_homekit_laser(bool enable)
{
    if (enable && LASER_PIN >= 0)
    {
        if (!assistLaser && userConfig->getLaserEnabled() && userConfig->getLaserHomeKit())
        {
            // Define Light accessory for parking assist laser
            // Create only if not already created, and user config requires it.
            new SpanAccessory(HOMEKIT_AID_LASER);
            new DEV_Info("Laser");
            assistLaser = new DEV_Light(Light_t::ASSIST_LASER);
            // Keep HomeKit in sync with the physical laser regardless of what
            // triggers a state change (web UI, vehicle presence, flash() auto-off).
            laser.onChange(notify_homekit_laser);
            homeSpan.updateDatabase();
            return true;
        }
    }
    else if (assistLaser)
    {
        // Delete the accessory, if it exists
        ESP_LOGI(TAG, "Deleting HomeKit Light Switch for Laser");
        if (homeSpan.deleteAccessory(HOMEKIT_AID_LASER))
        {
            assistLaser = nullptr;
            homeSpan.updateDatabase();
            return true;
        }
    }
    return false;
}
#endif

bool enable_service_homekit_room_occupancy(bool enable)
{
    // Only enable room occupancy if we have a motion sensor as well
    if (enable && motion)
    {
        if (!roomOccupancy)
        {
            // Define the Room Occupancy Sensor accessory...
            new SpanAccessory(HOMEKIT_AID_ROOM_OCCUPANCY);
            new DEV_Info("Room Occupancy");
            roomOccupancy = new DEV_Occupancy();
            return true;
        }
    }
    else if (roomOccupancy)
    {
        // Delete the accessory, if it exists
        ESP_LOGI(TAG, "Deleting HomeKit Occupancy Sensor accessory");
        if (homeSpan.deleteAccessory(HOMEKIT_AID_ROOM_OCCUPANCY))
        {
            roomOccupancy = nullptr;
            homeSpan.updateDatabase();
            garage_door.room_occupied = false;
            return true;
        }
    }
    return false;
}

bool enable_service_homekit_light(bool enable)
{
    // Dry contact (security type 3) cannot control lights
    if (userConfig->getGDOSecurityType() == 3)
    {
        ESP_LOGI(TAG, "Dry contact mode - light control not supported");
        return false;
    }

    if (enable)
    {
        if (!light)
        {
            // Define the Light accessory...
            ESP_LOGI(TAG, "Creating HomeKit Light Service");
            new SpanAccessory(HOMEKIT_AID_LIGHT_BULB);
            new DEV_Info("Light");
            light = new DEV_Light();
            homeSpan.updateDatabase();
            return true;
        }
    }
    else if (light)
    {
        // Delete the accessory, if it exists
        ESP_LOGI(TAG, "Deleting HomeKit Light Service");
        if (homeSpan.deleteAccessory(HOMEKIT_AID_LIGHT_BULB))
        {
            light = nullptr;
            homeSpan.updateDatabase();
            return true;
        }
    }
    return false;
}

bool enable_service_homekit_motion_sensor(bool enable)
{
    if (enable)
    {
        if (!motion)
        {
            // Only create if motion is possible (sensor detected OR triggers configured)
            if (garage_door.has_motion_sensor || userConfig->getMotionTriggers() != 0)
            {
                ESP_LOGI(TAG, "Creating HomeKit Motion Sensor Service");
                createMotionAccessories();
                homeSpan.updateDatabase();
                return true;
            }
            else
            {
                ESP_LOGI(TAG, "Cannot create motion service - no motion sensor and no triggers configured");
            }
        }
    }
    else if (motion)
    {
        // Delete the accessory, if it exists
        ESP_LOGI(TAG, "Deleting HomeKit Motion Sensor Service");
        // First disable room occupancy if it exists (depends on motion)
        enable_service_homekit_room_occupancy(false);
        if (homeSpan.deleteAccessory(HOMEKIT_AID_MOTION))
        {
            motion = nullptr;
            homeSpan.updateDatabase();
            return true;
        }
    }
    return false;
}

bool enable_service_homekit_stop(bool enable)
{
    if (enable)
    {
        if (!stopDoor)
        {
            // Define the Stop accessory...
            ESP_LOGI(TAG, "Creating HomeKit Stop Service");
            new SpanAccessory(HOMEKIT_AID_STOP);
            new DEV_Info("Stop");
            stopDoor = new DEV_Stop();
            homeSpan.updateDatabase();
            return true;
        }
    }
    else if (stopDoor)
    {
        // Delete the accessory, if it exists
        ESP_LOGI(TAG, "Deleting HomeKit Stop Service");
        if (homeSpan.deleteAccessory(HOMEKIT_AID_STOP))
        {
            stopDoor = nullptr;
            homeSpan.updateDatabase();
            return true;
        }
    }
    return false;
}

#ifdef RATGDO_ENCODER
bool enable_service_homekit_manually_operated(bool enable)
{
    if (enable)
    {
        if (!manuallyOperatedSensor)
        {
            // Define the Manually Operated accessory...
            ESP_LOGI(TAG, "Creating HomeKit Manually Operated Service");
            new SpanAccessory(HOMEKIT_AID_MANUALLY_OPERATED);
            new DEV_Info("Manually Operated");
            manuallyOperatedSensor = new DEV_ManuallyOperated();
            homeSpan.updateDatabase();
            return true;
        }
    }
    else if (manuallyOperatedSensor)
    {
        // Delete the accessory, if it exists
        ESP_LOGI(TAG, "Deleting HomeKit Manually Operated Service");
        if (homeSpan.deleteAccessory(HOMEKIT_AID_MANUALLY_OPERATED))
        {
            manuallyOperatedSensor = nullptr;
            homeSpan.updateDatabase();
            return true;
        }
    }
    return false;
}
#endif

/****************************************************************************
 * Setup HomeKit, HomeSpan version.
 */
void setup_homekit()
{
    if (homekit_setup_done || softAPmode)
        return;

    ESP_LOGI(TAG, "=== Setup HomeKit accessories and services ===");

    // homeSpan.setLogLevel(0); Zero is default (top level messages only), comment out so can be controlled by Improv setup.
    homeSpan.setSketchVersion(AUTO_VERSION);
    homeSpan.setHostNameSuffix("");
    homeSpan.setPortNum(5556);
    // We will manage LED flashing ourselves
    // homeSpan.setStatusPin(LED_BUILTIN);
    homeSpan.enableAutoStartAP();
    homeSpan.setApFunction(start_soft_ap);

    // Generate a QR Code ID from our MAC address, which should create unique pairing QR codes
    // for each of multiple devices on a network... although we do have to clip to 4 characters,
    // so we loose ~2 most significant bits.
    uint8_t mac[6];
    Network.macAddress(mac);
    uint32_t uid = (mac[3] << 16) + (mac[4] << 8) + mac[5];
    char setupID[6];
    toBase62(setupID, sizeof(setupID), uid); // always includes leading zeros
    ESP_LOGI(TAG, "HomeKit pairing QR Code ID: %s", &setupID[1]);
    HapQR qrCode;
    strlcpy(qrPayload, qrCode.get((uint32_t)25102023, &setupID[1], (uint8_t)Category::GarageDoorOpeners), sizeof(qrPayload));
    ESP_LOGI(TAG, "HomeKit QR setup payload: %s", qrPayload);
    homeSpan.setQRID(&setupID[1]);
    homeSpan.setPairingCode("25102023"); // On Oct 25, 2023, Chamberlain announced they were disabling API
                                         // access for "unauthorized" third parties.
    homeSpan.setWifiBegin(wifiBegin);
    homeSpan.setConnectionCallback(connectionCallback);
    homeSpan.setStatusCallback(statusCallback);

    homeSpan.begin(Category::Bridges, device_name, device_name_rfc1123, MODEL_NAME);

#ifdef CONFIG_FREERTOS_USE_TRACE_FACILITY
    new SpanUserCommand('t', "- print FreeRTOS task info", printTaskInfo);
#endif
    new SpanUserCommand('l', "- print RATGDO buffered message log", printLogInfo);
    new SpanUserCommand('d', "<level> - set ESP log level 0(none), 1(error), 2(warn), 3(info), 4(debug), 5(verbose)", setLogLevel);
#ifdef USE_GDOLIB
    new SpanUserCommand('m', "<percent> - move door to position between 0(open) and 100 (closed)", testMoveDoor);
#endif
#ifdef CRASH_DEBUG
    new SpanUserCommand('z', "- test function", testDelayFn);
#endif
    new SpanUserCommand('C', "switch to RATGDO CLI (and enable Improv WiFi provisioning)", enableImprov);

    // Define a bridge (as more than 3 accessories)
    new SpanAccessory(HOMEKIT_AID_BRIDGE);
    new DEV_Info(default_device_name);

    // Define the Garage Door accessory...
    new SpanAccessory(HOMEKIT_AID_GARAGE_DOOR);
    new DEV_Info(device_name);
    new Characteristic::Manufacturer(MANUF_NAME);
    new Characteristic::SerialNumber(Network.macAddress().c_str());
#ifdef RATGDO32_DISCO
    new Characteristic::Model(garage_door.has_distance_sensor ? MODEL_NAME_DISCO : MODEL_NAME);
#else
    new Characteristic::Model(MODEL_NAME);
#endif
    new Characteristic::FirmwareRevision(AUTO_VERSION);
    door = new DEV_GarageDoor();

    // Dry contact (security type 3) cannot control lights
    if (userConfig->getGDOSecurityType() != 3)
    {
        // Only create Light accessory if enabled in settings (default: true)
        if (userConfig->getLightHomeKit())
        {
            // Define the Light accessory...
            new SpanAccessory(HOMEKIT_AID_LIGHT_BULB);
            new DEV_Info("Light");
            light = new DEV_Light();
        }
        else
        {
            ESP_LOGI(TAG, "Light HomeKit accessory disabled in settings");
        }
    }
    else
    {
        ESP_LOGI(TAG, "Dry contact mode. Disabling light switch service");
    }

    // only create motion if we know we have motion sensor(s) AND it's enabled in settings
    garage_door.has_motion_sensor = (bool)read_door_int(nvram_has_motion);
    if (garage_door.has_motion_sensor || userConfig->getMotionTriggers() != 0)
    {
        if (userConfig->getMotionHomeKit())
        {
            createMotionAccessories();
        }
        else
        {
            ESP_LOGI(TAG, "Motion HomeKit accessory disabled in settings");
        }
    }
    else
    {
        ESP_LOGI(TAG, "No motion sensor. Skipping motion service");
    }

#ifdef RATGDO32_DISCO
    // only create sensors if we know we have time-of-flight distance sensor
    garage_door.has_distance_sensor = (bool)read_door_int(nvram_has_distance);
    if (garage_door.has_distance_sensor)
    {
        enable_service_homekit_vehicle(userConfig->getVehicleHomeKit());
    }
    else
    {
        ESP_LOGI(TAG, "No vehicle presence sensor. Skipping motion and occupancy services");
    }
#endif
    // Create a room occupancy sensor if timer for it is greater than 0
    enable_service_homekit_room_occupancy(userConfig->getOccupancyDuration() > 0);
    // Create a stop service if enabled in settings
    enable_service_homekit_stop(userConfig->getStopDoorHomeKit());

    // Auto poll starts up a new FreeRTOS task to do the HomeKit comms
    // so no need to handle in our Arduino loop.
    homeSpan.autoPoll(HOMESPAN_STACK_SIZE, 1, 0);
    homespanTask = homeSpan.getAutoPollTask();
    homekit_setup_done = true;
}

void queueSendHelper(QueueHandle_t q, GDOEvent e, const char *txt)
{
    if (!q || xQueueSend(q, &e, 0) == errQUEUE_FULL)
    {
        ESP_LOGE(TAG, "Could not queue homekit notify of %s state: %d", txt, e.value.u);
    }
}

void homekit_unpair()
{
    if (!isPaired)
        return;

    homeSpan.processSerialCommand("U");
}

/****************************************************************************
 * Accessory Information Handler
 */
DEV_Info::DEV_Info(const char *name) : Service::AccessoryInformation()
{
    new Characteristic::Identify();
    new Characteristic::Name(name);
}

boolean DEV_Info::update()
{
    ESP_LOGI(TAG, "Request to identify accessory, flash LED, etc.");
    // LED, Laser and Tone calls are all asynchronous.  We will illuminate LED and Laser
    // for 2 seconds, during which we will play tone.  Function will return after 1.5 seconds.
    led.flash(2000);
#ifdef RATGDO32_DISCO
    laser.flash(2000);
    tone(BEEPER_PIN, 1300);
    delay(500);
    tone(BEEPER_PIN, 2000);
    delay(500);
    tone(BEEPER_PIN, 1300);
    delay(500);
    tone(BEEPER_PIN, 2000, 500);
#endif
    return true;
}

/****************************************************************************
 * Garage Door Service Handler
 */
DEV_GarageDoor::DEV_GarageDoor() : Service::GarageDoorOpener()
{
    ESP_LOGI(TAG, "Configuring HomeKit Garage Door Service");
    event_q = xQueueCreate(10, sizeof(GDOEvent));
    current = new Characteristic::CurrentDoorState(current->CLOSED);
    target = new Characteristic::TargetDoorState(target->CLOSED);
    obstruction = new Characteristic::ObstructionDetected(obstruction->NOT_DETECTED);
    if (userConfig->getGDOSecurityType() != 3)
    {
        // Dry contact cannot control lock ?
        lockCurrent = new Characteristic::LockCurrentState(lockCurrent->UNKNOWN);
        lockTarget = new Characteristic::LockTargetState(lockTarget->UNLOCK);
    }
    else
    {
        lockCurrent = nullptr;
        lockTarget = nullptr;
    }
}

boolean DEV_GarageDoor::update()
{
    // HomeSpan calls update() when any characteristic in this service changes.
    // Only act on the characteristic(s) that were actually written.
    if (target->updated())
    {
        ESP_LOGD(TAG, "Garage Door Characteristics Update, door target: %s", DOOR_STATE(target->getNewVal()));
        GarageDoorCurrentState state = (target->getNewVal() == target->OPEN) ? open_door() : close_door();
        obstruction->setVal(false);
        current->setVal(state);
    }

    if (userConfig->getGDOSecurityType() != 3 && lockTarget && lockTarget->updated())
    {
        // Dry contact cannot control lock
        set_lock(lockTarget->getNewVal() == lockTarget->LOCK);
    }
    return true;
}

void DEV_GarageDoor::loop()
{
    if (uxQueueMessagesWaiting(event_q) > 0)
    {
        GDOEvent e;
        xQueueReceive(event_q, &e, 0);
        if (e.c == current)
            ESP_LOGD(TAG, "Set current door state: %s", DOOR_STATE(e.value.u));
        else if (e.c == target)
            ESP_LOGD(TAG, "Set target door state: %s", DOOR_STATE(e.value.u));
        else if (e.c == obstruction)
            ESP_LOGD(TAG, "Set obstruction: %s", e.value.u ? "Obstructed" : "Clear");
        else if (e.c == lockCurrent)
            ESP_LOGD(TAG, "Set current lock state: %s", LOCK_STATE(e.value.u));
        else if (e.c == lockTarget)
            ESP_LOGD(TAG, "Set target lock state: %s", LOCK_STATE(e.value.u));
        else
            ESP_LOGD(TAG, "Set Unknown: %d", e.value.u);
        e.c->setVal(e.value.u);
    }
}

/****************************************************************************
 * Light Service Handler
 */
DEV_Light::DEV_Light(Light_t type) : Service::LightBulb()
{
    DEV_Light::type = type;
    if (type == Light_t::GDO_LIGHT)
        ESP_LOGI(TAG, "Configuring HomeKit Light Service for GDO Light");
    else if (type == Light_t::ASSIST_LASER)
        ESP_LOGI(TAG, "Configuring HomeKit Light Service for Laser");
    event_q = xQueueCreate(10, sizeof(GDOEvent));
    DEV_Light::on = new Characteristic::On(DEV_Light::on->OFF);
}

boolean DEV_Light::update()
{
    if (this->type == Light_t::GDO_LIGHT)
    {
        set_light(DEV_Light::on->getNewVal<bool>());
    }
#ifdef RATGDO32_DISCO
    else if (this->type == Light_t::ASSIST_LASER)
    {
        if (on->getNewVal<bool>())
        {
            ESP_LOGI(TAG, "Turn parking assist laser on");
            laser.on();
        }
        else
        {
            ESP_LOGI(TAG, "Turn parking assist laser off");
            laser.off();
        }
    }
#endif
    return true;
}

void DEV_Light::loop()
{
    if (uxQueueMessagesWaiting(event_q) > 0)
    {
        GDOEvent e;
        xQueueReceive(event_q, &e, 0);
        if (this->type == Light_t::GDO_LIGHT)
            ESP_LOGD(TAG, "Light has turned %s", e.value.b ? "on" : "off");
        else if (this->type == Light_t::ASSIST_LASER)
            ESP_LOGD(TAG, "Parking assist laser has turned %s", e.value.b ? "on" : "off");
        DEV_Light::on->setVal(e.value.b);
    }
}

/****************************************************************************
 * Motion Service Handler
 */
DEV_Motion::DEV_Motion(const char *name) : Service::MotionSensor()
{
    ESP_LOGI(TAG, "Configuring HomeKit Motion Service for %s", name);
    event_q = xQueueCreate(10, sizeof(GDOEvent));
    strlcpy(this->name, name, sizeof(this->name));
    DEV_Motion::motion = new Characteristic::MotionDetected(motion->NOT_DETECTED);
}

void DEV_Motion::loop()
{
    if (uxQueueMessagesWaiting(event_q) > 0)
    {
        GDOEvent e;
        xQueueReceive(event_q, &e, 0);
        ESP_LOGD(TAG, "%s %s", name, e.value.b ? "detected" : "reset");
        DEV_Motion::motion->setVal(e.value.b);
    }
}

/****************************************************************************
 * Occupancy Service Handler
 */
DEV_Occupancy::DEV_Occupancy() : Service::OccupancySensor()
{
    ESP_LOGI(TAG, "Configuring HomeKit Occupancy Service");
    event_q = xQueueCreate(10, sizeof(GDOEvent));
    DEV_Occupancy::occupied = new Characteristic::OccupancyDetected(occupied->NOT_DETECTED);
}

void DEV_Occupancy::loop()
{
    if (uxQueueMessagesWaiting(event_q) > 0)
    {
        GDOEvent e;
        xQueueReceive(event_q, &e, 0);
        ESP_LOGD(TAG, "%s occupancy %s", (this == vehicle) ? "Vehicle" : "Room", e.value.b ? "detected" : "reset");
        DEV_Occupancy::occupied->setVal(e.value.b);
    }
}

/****************************************************************************
 * Switch Service Handler
 */
DEV_Stop::DEV_Stop() : Service::Switch()
{
    ESP_LOGI(TAG, "Configuring HomeKit Switch Service for stop door action");
    event_q = xQueueCreate(10, sizeof(GDOEvent));
    DEV_Stop::on = new Characteristic::On(DEV_Stop::on->OFF);
}

boolean DEV_Stop::update()
{
    if (on->getNewVal<bool>())
    {
        ESP_LOGD(TAG, "Stop door action triggered from HomeKit");
        stop_door();
        // Now immediately reset the switch to off, so it can be triggered again for the next stop action.
        GDOEvent e;
        e.c = nullptr;
        e.value.b = false;
        queueSendHelper(this->event_q, e, "stop switch");
    }
    return true;
}

void DEV_Stop::loop()
{
    if (uxQueueMessagesWaiting(event_q) > 0)
    {
        GDOEvent e;
        xQueueReceive(event_q, &e, 0);
        ESP_LOGD(TAG, "Stop switch has turned %s", e.value.b ? "on" : "off");
        DEV_Stop::on->setVal(e.value.b);
    }
}

#ifdef RATGDO_ENCODER
/****************************************************************************
 * Manually Operated Contact Sensor Service Handler
 */
DEV_ManuallyOperated::DEV_ManuallyOperated() : Service::ContactSensor()
{
    ESP_LOGI(TAG, "Configuring HomeKit Contact Sensor Service for manually operated state");
    event_q = xQueueCreate(10, sizeof(GDOEvent));
    DEV_ManuallyOperated::state = new Characteristic::ContactSensorState(state->DETECTED);
}

void DEV_ManuallyOperated::loop()
{
    if (uxQueueMessagesWaiting(event_q) > 0)
    {
        GDOEvent e;
        xQueueReceive(event_q, &e, 0);
        ESP_LOGD(TAG, "Manually Operated contact sensor has turned %s", e.value.b ? "open" : "closed");
        DEV_ManuallyOperated::state->setVal(e.value.b ? state->NOT_DETECTED : state->DETECTED);
    }
}
#endif

/****************************************************************************
 * HomeKit notification functions only for ESP32
 */
void notify_homekit_vehicle_occupancy(bool vehicleDetected)
{
    if (!isPaired || !vehicle)
        return;

    GDOEvent e;
    e.c = nullptr;
    e.value.b = vehicleDetected;
    queueSendHelper(vehicle->event_q, e, "vehicle");
}

void notify_homekit_room_occupancy(bool occupied)
{
    if (!isPaired || !roomOccupancy)
        return;

    GDOEvent e;
    e.c = nullptr;
    e.value.b = garage_door.room_occupied = occupied;
    garage_door.room_occupancy_timeout = (!occupied) ? 0 : _millis() + userConfig->getOccupancyDuration() * 1000; // convert seconds to milliseconds
    queueSendHelper(roomOccupancy->event_q, e, "room occupancy");
}

void notify_homekit_laser(bool on)
{
    if (!isPaired || !assistLaser)
        return;

    GDOEvent e;
    e.c = nullptr;
    e.value.b = on;
    queueSendHelper(assistLaser->event_q, e, "laser");
}

void notify_homekit_vehicle_arriving(bool vehicleArriving)
{
    if (!isPaired || !arriving)
        return;

    GDOEvent e;
    e.c = nullptr;
    e.value.b = vehicleArriving;
    queueSendHelper(arriving->event_q, e, "arriving");
}

void notify_homekit_vehicle_departing(bool vehicleDeparting)
{
    if (!isPaired || !departing)
        return;

    GDOEvent e;
    e.c = nullptr;
    e.value.b = vehicleDeparting;
    queueSendHelper(departing->event_q, e, "departing");
}

#ifdef RATGDO_ENCODER
void notify_homekit_manually_operated(bool state)
{
    if (!isPaired || !manuallyOperatedSensor)
        return;

    GDOEvent e;
    e.c = nullptr;
    e.value.b = state;
    queueSendHelper(manuallyOperatedSensor->event_q, e, "manually operated");
}
#endif

// on ESP8266 this is provided by the Arduino HomeKit library
bool homekit_is_paired()
{
    return isPaired;
}
#endif // ESP8266

/****************************************************************************
 * HomeKit notification functions common to both ESP8266 and ESP32
 */
void notify_homekit_target_door_state_change(GarageDoorTargetState state)
{
    garage_door.target_state = state;
    // Ignore invalid states
    if (state == 0xFF)
        return;
#ifdef ESP32
    if (!isPaired)
        return;

    GDOEvent e;
    e.c = door->target;
    e.value.u = (uint8_t)garage_door.target_state;
    queueSendHelper(door->event_q, e, "target door");
#else
    if (!arduino_homekit_get_running_server())
        return;

    homekit_characteristic_notify(&target_door_state, HOMEKIT_UINT8_CPP(garage_door.target_state));
#endif
}

void notify_homekit_current_door_state_change(GarageDoorCurrentState state)
{
    garage_door.current_state = state;
    // Ignore invalid states
    if (state == 0xFF)
        return;
#ifdef ESP32
    if (!isPaired)
        return;

    GDOEvent e;
    e.c = door->current;
    e.value.u = (uint8_t)garage_door.current_state;
    queueSendHelper(door->event_q, e, "current door");

#ifdef RATGDO32_DISCO
    // Notify the vehicle presence code that door state is changing
    if (garage_door.current_state == GarageDoorCurrentState::CURR_OPENING)
        doorOpening();
    if (garage_door.current_state == GarageDoorCurrentState::CURR_CLOSING)
        doorClosing();
#endif
#else
    if (!arduino_homekit_get_running_server())
        return;

    homekit_characteristic_notify(&current_door_state, HOMEKIT_UINT8_CPP(garage_door.current_state));
#endif
}

void notify_homekit_target_lock(LockTargetState state)
{
    garage_door.target_lock = state;
    // Ignore invalid states
    if (state == 0xFF)
        return;
#ifdef ESP32
    if (!isPaired)
        return;

    GDOEvent e;
    e.c = door->lockTarget;
    e.value.u = (uint8_t)garage_door.target_lock;
    queueSendHelper(door->event_q, e, "target lock");
#else
    if (!arduino_homekit_get_running_server())
        return;

    homekit_characteristic_notify(&target_lock_state, HOMEKIT_UINT8_CPP(garage_door.target_lock));
#endif
}

void notify_homekit_current_lock(LockCurrentState state)
{
    garage_door.current_lock = state;
    // Ignore invalid states
    if (state == 0xFF)
        return;
#ifdef ESP32
    if (!isPaired)
        return;

    GDOEvent e;
    e.c = door->lockCurrent;
    e.value.u = (uint8_t)garage_door.current_lock;
    queueSendHelper(door->event_q, e, "current lock");
#else
    if (!arduino_homekit_get_running_server())
        return;

    homekit_characteristic_notify(&current_lock_state, HOMEKIT_UINT8_CPP(garage_door.current_lock));
#endif
}

void notify_homekit_obstruction(bool state)
{
    garage_door.obstructed = state;
#ifdef ESP32
    if (!isPaired)
        return;

    GDOEvent e;
    e.c = door->obstruction;
    e.value.b = garage_door.obstructed;
    queueSendHelper(door->event_q, e, "obstruction");

#ifdef RATGDO32_DISCO
    // Notify the vehicle presence code that state is changing
    if (garage_door.obstructed)
        doorObstructed();
#endif
#else
    if (!arduino_homekit_get_running_server())
        return;

    homekit_characteristic_notify(&obstruction_detected, HOMEKIT_BOOL_CPP(garage_door.obstructed));
#endif
}

void notify_homekit_light(bool state)
{
    garage_door.light = state;
#ifdef ESP32
    if (!isPaired || !light)
        return;

    GDOEvent e;
    e.c = nullptr;
    e.value.b = garage_door.light;
    queueSendHelper(light->event_q, e, "light");
#else
    if (!arduino_homekit_get_running_server())
        return;

    homekit_characteristic_notify(&light_state, HOMEKIT_BOOL_CPP(garage_door.light));
#endif
}

void enable_service_homekit_motion(bool reboot)
{
#ifdef ESP32
    // only create if not already created AND motion accessory is enabled in settings
    if (!garage_door.has_motion_sensor)
    {
        write_door_int(nvram_has_motion, 1);
        garage_door.has_motion_sensor = true;
        if (userConfig->getMotionHomeKit())
        {
            createMotionAccessories();
        }
        if (reboot)
        {
            sync_and_restart();
        }
    }
#else
    write_door_int(nvram_has_motion, 1);
    if (reboot)
    {
        sync_and_restart();
    }
#endif
}

void notify_homekit_motion(bool state)
{
    garage_door.motion = state;
    garage_door.motion_timer = (!state) ? 0 : _millis() + MOTION_TIMER_DURATION;
#ifdef ESP32
    if (!isPaired || !motion)
        return;

    GDOEvent e;
    e.c = nullptr;
    e.value.b = garage_door.motion;
    queueSendHelper(motion->event_q, e, "motion");
#else
    if (!arduino_homekit_get_running_server())
        return;

    homekit_characteristic_notify(&motion_detected, HOMEKIT_BOOL_CPP(garage_door.motion));
#endif
#ifndef ESP8266
    if (state)
        notify_homekit_room_occupancy(true);
#endif
}
