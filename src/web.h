/****************************************************************************
 * RATGDO HomeKit
 * https://ratcloud.llc
 * https://github.com/PaulWieland/ratgdo
 *
 * Copyright (c) 2023-25 David A Kerr... https://github.com/dkerr64/
 * All Rights Reserved.
 * Licensed under terms of the GPL-3.0 License.
 *
 * Contributions acknowledged from
 * Brandon Matthews... https://github.com/thenewwazoo
 * Jonathan Stroud...  https://github.com/jgstroud
 *
 */
#pragma once

// C/C++ language includes
// none

// ESP system includes
#ifdef ESP32
#define PROGMEM // so it is no-op in webcontent.h
#include <WebServer.h>
extern WebServer server;
#else
#include <ESP8266WebServer.h>
extern ESP8266WebServer server;
#endif

// RATGDO project includes
// none

extern void setup_web();
extern void web_loop();

extern void handle_notfound();
extern void handle_reboot();
extern void factoryReset();

extern void load_page(const char *page);

extern void build_status_json(char *json);

extern const char response400invalid[];
extern const char type_txt[];
extern const char type_html[];

// Status field names used by JSON and mDNS TXT responses.
constexpr char status_macAddress[] PROGMEM = "macAddress";
constexpr char status_wifiBSSID[] PROGMEM = "wifiBSSID";
constexpr char status_paired[] PROGMEM = "paired";
constexpr char status_garageDoorState[] PROGMEM = "garageDoorState";
constexpr char status_garageLockState[] PROGMEM = "garageLockState";
constexpr char status_garageLightOn[] PROGMEM = "garageLightOn";
constexpr char status_garageMotion[] PROGMEM = "garageMotion";
constexpr char status_pinBasedObst[] PROGMEM = "pinBasedObst";
constexpr char status_garageObstructed[] PROGMEM = "garageObstructed";
constexpr char status_garageSec1Emulated[] PROGMEM = "garageSec1Emulated";
constexpr char status_batteryState[] PROGMEM = "batteryState";
constexpr char status_openingsCount[] PROGMEM = "openingsCount";
constexpr char status_builtInTTCremaining[] PROGMEM = "builtInTTCremaining";
constexpr char status_builtInTTChold[] PROGMEM = "builtInTTChold";
constexpr char status_openDuration[] PROGMEM = "openDuration";
constexpr char status_closeDuration[] PROGMEM = "closeDuration";
constexpr char status_ttcActive[] PROGMEM = "ttcActive";
constexpr char status_upTime[] PROGMEM = "upTime";
constexpr char status_gitRepo[] PROGMEM = "gitRepo";
constexpr char status_manufacturer[] PROGMEM = "manufacturer";
constexpr char status_model[] PROGMEM = "model";
constexpr char status_userName[] PROGMEM = "userName";
constexpr char status_firmwareVersion[] PROGMEM = "firmwareVersion";
constexpr char status_wifiSSID[] PROGMEM = "wifiSSID";
constexpr char status_wifiRSSI[] PROGMEM = "wifiRSSI";
constexpr char status_lockedAP[] PROGMEM = "lockedAP";
constexpr char status_freeHeap[] PROGMEM = "freeHeap";
constexpr char status_minHeap[] PROGMEM = "minHeap";
constexpr char status_crashCount[] PROGMEM = "crashCount";
constexpr char status_serverTime[] PROGMEM = "serverTime";
constexpr char status_qrPayload[] PROGMEM = "qrPayload";
constexpr char status_openHistory[] PROGMEM = "openHistory";
constexpr char status_closeHistory[] PROGMEM = "closeHistory";
constexpr char status_minStack[] PROGMEM = "minStack";
constexpr char status_webRequests[] PROGMEM = "webRequests";
constexpr char status_webMaxResponseTime[] PROGMEM = "webMaxResponseTime";
constexpr char status_serverTimeStr[] PROGMEM = "serverTimeStr";
constexpr char status_uploadPercent[] PROGMEM = "uploadPercent";
constexpr char status_includeSensitive[] PROGMEM = "includeSensitive";
#ifndef USE_GDOLIB
constexpr char status_gdoFirmware[] PROGMEM = "gdoFirmware";
#endif
#ifdef ESP8266
constexpr char status_accessoryID[] PROGMEM = "accessoryID";
constexpr char status_clients[] PROGMEM = "clients";
#endif
#ifndef ESP8266
constexpr char status_ipv6Addresses[] PROGMEM = "ipv6Addresses";
constexpr char status_maxAllocHeap[] PROGMEM = "maxAllocHeap";
constexpr char status_minHomeSpanStack[] PROGMEM = "minHomeSpanStack";
#endif
#ifdef RATGDO_ENCODER
constexpr char status_manuallyOperated[] PROGMEM = "manuallyOperated";
constexpr char status_encDoorPosition[] PROGMEM = "encDoorPosition";
constexpr char status_encSteps[] PROGMEM = "encSteps";
#endif
#ifdef RATGDO32_DISCO
constexpr char status_vehicleStatus[] PROGMEM = "vehicleStatus";
constexpr char status_assistLaser[] PROGMEM = "assistLaser";
constexpr char status_distanceSensor[] PROGMEM = "distanceSensor";
constexpr char status_vehicleDist[] PROGMEM = "vehicleDist";
#endif

extern _millis_t lastDoorUpdateAt;
extern _millis_t lastDoorOpenAt;
extern _millis_t lastDoorCloseAt;

extern bool web_setup_done;
extern bool protectSensitive;

extern void notify_new_ipv4_address();
extern void notify_new_ipv6_address();

enum BroadcastType : uint8_t
{
    RATGDO_STATUS = 1,
    LOG_MESSAGE = 2,
};
void SSEBroadcastState(const char *data, BroadcastType type = RATGDO_STATUS);
