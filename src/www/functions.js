/***********************************************************************
 * homekit-ratgdo web page javascript functions
 *
 * Copyright (c) 2023-26 David Kerr, https://github.com/dkerr64
 *
 */

// Global vars...
var isESP8266 = false;          // set true if running on ESP8266 original ratgdo
var serverStatus = {};          // object into which all server status is held.
var checkHeartbeat = undefined; // setTimeout for heartbeat timeout
var evtSource = undefined;      // for Server Sent Events (SSE)
var delayStatusFn = [];         // to keep track of possible checkStatus timeouts
const clientUUID = uuidv4();    // uniquely identify this session
var rebootSeconds = 10;         // How long to wait before reloading page after reboot
var setGDOcmds = {              // setGDO commands that are not sent from server nor exist in HTML
    credentials: "",
    updateUnderway: "",
    resetDoor: false,
    softAPmode: false,
    factoryReset: false,
    resetEncoderCal: false,
};
var gitUser = "ratgdo";         // default git user.
var gitRepo = "homekit-ratgdo"; // default git repository.

var passwordHash = undefined;
const www_realm = "RATGDO Login Required";

// See... https://github.com/nayarsystems/posix_tz_db
// This is CSV form of the data, available at this web page.
const timeZonesURL = "https://raw.githubusercontent.com/nayarsystems/posix_tz_db/refs/heads/master/zones.csv";
// Default CSV used only if unable to retrieve full list from above URL
const timeZoneDefaults = '"Etc/UTC","UTC0"\n' +
    '"America/New_York","EST5EDT,M3.2.0,M11.1.0"\n' +
    '"America/Chicago","CST6CDT,M3.2.0,M11.1.0"\n' +
    '"America/Denver","MST7MDT,M3.2.0,M11.1.0"\n' +
    '"America/Phoenix","MST7"\n' +
    '"America/Los_Angeles","PST8PDT,M3.2.0,M11.1.0"\n' +
    '"America/Anchorage","AKST9AKDT,M3.2.0,M11.1.0"\n' +
    '"Pacific/Honolulu","HST10"';
var timeZones = new Array();
var timeZonesLoaded = false;
var tzOptions = { timeZone: "Etc/UTC", timeZoneName: "short" };
var tzFormat = undefined; // Use default format in the browser locale

// very simple, work for above
function tzToArray(str) {
    ar = str.split('\n');
    ar.forEach((element, index) => {
        // strip the double quotes and replace comma separator with a semicolon.
        ar[index] = element.slice(1, -1).replace('","', ';');
    });
    return ar;
}

async function loadTimeZones() {
    timeZonesLoaded = false;
    var tzCSV = "";
    var maxLength = 0;
    try {
        const response = await fetch(timeZonesURL, {
            method: "GET",
            cache: "no-cache",
            redirect: "follow"
        })
            .catch((error) => {
                console.warn(`Promise rejection error fetching time zone information: ${error}`);
                throw ("Promise rejection");
            });
        if (!response.ok || response.status !== 200) {
            console.warn(`Error RC ${response.status} fetching time zone information.`);
            throw ("Error RC");
        }
        tzCSV = await response.text();
    }
    catch {
        // failed to retrieve timezones so use built-in defaults
        tzCSV = timeZoneDefaults;
        console.warn("Failed to load timezones");
    }
    // Now convert it into our global array
    timeZones.length = 0;
    timeZones = tzCSV.split('\n');
    timeZones.forEach((element, index) => {
        // strip the double quotes and replace comma separator with a semicolon.
        timeZones[index] = element.slice(1, -1).replace('","', ';');
        if (timeZones[index].length > maxLength)
            maxLength = timeZones[index].length;
    });
    timeZonesLoaded = true;
    console.log(`Loaded ${timeZones.length} timezones, maximum length of strings: ${maxLength}`);
}

function waitTimeZoneLoad() {
    return new Promise((resolve) => {
        const loop = () => timeZonesLoaded === true ? resolve(timeZonesLoaded) : setTimeout(loop);
        loop();
    });
}

async function setServerTimeZone(location) {
    console.log(`Set server time zone for: ${location}`);
    if (!timeZonesLoaded)
        await waitTimeZoneLoad();
    const index = timeZones.findIndex(tz => tz.includes(location));
    if (index >= 0) {
        console.log(`Found at ${index}: ${timeZones[index]}`);
        await setGDO("timeZone", timeZones[index]);
    }
    else {
        console.log("Time zone not found, tell server to use UTC.");
        await setGDO("timeZone", "Etc/UTC;UTC0");
    }
}

// convert milliseconds to dd:hh:mm:ss used to calculate server uptime
function msToTime(duration) {
    var milliseconds = Math.floor((duration % 1000) / 100),
        seconds = Math.floor((duration / 1000) % 60),
        minutes = Math.floor((duration / (1000 * 60)) % 60),
        hours = Math.floor((duration / (1000 * 60 * 60)) % 24),
        days = Math.floor((duration / (1000 * 60 * 60 * 24)));

    hours = (hours < 10) ? "0" + hours : hours;
    minutes = (minutes < 10) ? "0" + minutes : minutes;
    seconds = (seconds < 10) ? "0" + seconds : seconds;

    return days + ":" + hours + ":" + minutes + ":" + seconds;
}

// Show or hide the syslog IP field
function toggleSyslog() {
    document.getElementById("syslogTable").style.display = (this.event.target.checked) ? "table" : "none";
    if (!this.event.target.checked) {
        // If hiding (turning off syslog IP) then erase any addresses that may be set.
        Array.from(document.getElementsByClassName("syslogIPinput")).forEach(function (inputField) {
            inputField.value = "";
        });
        // And reset the facility number to current value;
        document.getElementById("syslogFacility").value = serverStatus.syslogFacility;
    }
}

function toggleDCOpenClose(radio) {
    let value = radio.value;
    document.getElementById("dcOpenClose").disabled = (value == 3);
    document.getElementById("obstFromStatus").disabled = (value == 3);
    document.getElementById("useToggle").disabled = (value != 2);
    document.getElementById("lightHomeKit").disabled = (value == 3);
    document.getElementById("dcDebounceDurationRow").style.opacity = (value == 3) ? 1 : 0.5;
    document.getElementById("dcDebounceDuration").disabled = (value != 3);
    document.getElementById("motionMotion").disabled = (value != 2);
    // document.getElementById("encoderEnabled").disabled = (value != 3);
    document.getElementById("wpDisconnectOnTx").disabled = (value != 1);
    toggleEncoderOptions();
    toggleHardwiredBypassRow();
}

function toggleHardwiredBypassRow() {
    const supportsHardwired = !document.getElementById("gdodrycontact").checked;
    const hardwiredEnabled = document.getElementById("dcOpenClose").checked;
    const checkbox = document.getElementById("dcBypassTTC");
    const enabled = supportsHardwired && hardwiredEnabled;
    checkbox.disabled = !enabled;
}

function toggleProtectSensitive() {
    const enabled = document.getElementById("pwreq").checked;
    const checkbox = document.getElementById("protectSensitive");
    checkbox.disabled = !enabled;
}

function toggleEncoderOptions() {
    const enabled = document.getElementById("encoderEnabled").checked;
    const uiDisabled = document.getElementById("encoderEnabled").disabled;
    document.getElementById("encoderReversed").disabled = uiDisabled || !enabled;
    document.getElementById("resetEncoderCalBtn").disabled = uiDisabled || !enabled;
    document.getElementById("encStepsRow").style.opacity = uiDisabled || !enabled ? 0.5 : 1;
}

// enable laser
function enableLaser(value) {
    document.getElementById('laserHomeKit').disabled = !value;
    document.getElementById('laserOnDoorOpen').disabled = !value;
    document.getElementById("laserButton").style.display = (value) ? "inline-block" : "none";
    document.getElementById("assistDuration").disabled = !value;
    document.getElementById("parkAssist").style.opacity = value ? "1" : "0.5";
}

// Show or hide the static IP fields
function toggleStaticIP() {
    document.getElementById("staticIPtable").style.display = (this.event.target.checked) ? "table" : "none";
    if (!this.event.target.checked) {
        // If hiding (turning off static IP) then erase any addresses that may be set.
        Array.from(document.getElementsByClassName("staticIPinput")).forEach(function (inputField) {
            inputField.value = "";
        });
    }
}

// Show or hide the syslog IP field
function toggleTimeZone() {
    const enabled = this.event.target.checked;
    document.getElementById("ntpServerRow").style.opacity = enabled ? 1 : 0.5;
    document.getElementById("ntpServer").disabled = !enabled;
    document.getElementById("timeZoneRow").style.opacity = enabled ? 1 : 0.5;
    document.getElementById("timeZoneInput").disabled = !enabled;
    // called for both checked and unchecked... to reset selection if necessary.
    loadTZinfo(document.getElementById("timeZoneInput"));
}

async function loadTZinfo(list) {
    if (list.length <= 1) {
        // not populated yet
        if (!timeZonesLoaded)
            await waitTimeZoneLoad();
        timeZones.forEach((element) => {
            let option = document.createElement("option");
            let info = element.split(';');
            option.text = info[0];
            option.value = info[1];
            list.add(option);
        });
    }
    // select current value
    const index = timeZones.indexOf(serverStatus.timeZone);
    if (index >= 0) {
        list.selectedIndex = index;
    }
}

function showQrCode(payload) {
    if (serverStatus.paired)
        return;

    console.log(`Create QR code for ${payload}`);
    var qrcode = new QRCode(document.getElementById("qr-svg"), {
        width: 300,
        height: 300,
        useSVG: true
    });
    qrcode.makeCode(payload);
}

function copyToClipboard(event) {
    const codeBlock = event.target.closest('.copy');
    const copyButton = codeBlock.querySelector('.copyBtn');
    const copiedText = codeBlock.querySelector('.copied');
    const textToCopy = codeBlock.querySelector('.copyTxt');

    // get the text
    const text = textToCopy.innerHTML;
    var success = false;

    // check if in https (secure) environment
    if (window.isSecureContext && navigator.clipboard && Object.hasOwn(navigator.clipboard, "writeText")) {
        // copy to clipboard
        navigator.clipboard.writeText(text)
            .then(() => {
                success = true;
            })
            .catch(err => {
                console.error('Unable to copy to clipboard ', err);
            });
    } else {
        const textArea = document.createElement("textarea");
        // Set the text to be copied into the textarea
        textArea.value = text;
        // Append to the DOM
        document.body.appendChild(textArea);
        // Select and execute the copy command
        textArea.focus();
        textArea.select();
        try {
            // still works on most broswers
            document.execCommand('copy');
            success = true;
        } catch (err) {
            console.error('Unable to copy to clipboard (Fallback failed) ', err);
        }
        // Remove the now-unnecessary element
        document.body.removeChild(textArea);
    }

    if (success) {
        // Show success message
        copyButton.style.visibility = 'hidden';
        copiedText.style.visibility = 'visible';
        // Hide the message after short delay
        setTimeout(() => {
            copiedText.style.visibility = 'hidden';
            copyButton.style.visibility = 'visible';
        }, 500);
    }
    else {
        console.error('Unable to copy to clipboard (success false)');
    }
}

function makeRfc1123(src) {
    // Make device name RFC1123 compliant (simple, just checking for the basics)
    // RFC1123 allows up to 63 characters, [a-z][A-Z][0-9][-.] and no dash or period in first or last char.
    let dest = src.substring(0, 63);
    while (dest.length > 0 && (dest[0] === '-' || dest[0] === '.')) {
        dest = dest.substring(1);
    }
    dest = dest.replace(/[^a-zA-Z0-9.]/g, '-');
    while (dest.length > 0 && (dest.slice(-1) === '-' || dest.slice(-1) === '.')) {
        dest = dest.substring(0, dest.length - 1);
    }
    return dest;
}

function capitalizeFirstLetter(val) {
    return String(val).charAt(0).toUpperCase() + String(val).slice(1);
}

// Show or hide the warning about GDO's built-in automatic close timer
function showTTCwarning(TTCvalue, TTCremaining, TTChold) {
    if (TTCvalue == 0) {
        // built-in automatic close is off, hide the warning
        document.getElementById("builtInTTCValue").innerText = "Off";
        document.getElementById("builtInUnits").style.display = "none";
        document.getElementById("builtInWarning").style.display = "none";
        document.getElementById("autoCloseWarning").style.display = "none";
    }
    else {
        // built-in automatic close is enabled for TTCvalue seconds
        if (TTCremaining) {
            // If we are in active countdown display mins:secs until time out
            let units = "minutes";
            let mins = Math.floor(TTCremaining / 60);
            const secs = (TTCremaining % 60 < 10) ? '0' + (TTCremaining % 60) : (TTCremaining % 60);
            if (mins > 0) {
                mins = mins + ':';
            } else {
                mins = "";
                units = "seconds";
            }
            if (TTChold) {
                // Active countdown is on hold
                document.getElementById("autoCloseValue").innerHTML = `holding&nbsp;at&nbsp;${mins}${secs}&nbsp;${units}`;
            }
            else {
                document.getElementById("autoCloseValue").innerHTML = `in&nbsp;${mins}${secs}&nbsp;${units}`;
            }
        } else {
            // If not in countdown then display minutes that automatic close is set at
            const mins = Math.floor(TTCvalue / 60);
            const secs = (TTCvalue % 60 == 0) ? "" : (TTCvalue % 60 < 10) ? ':0' + (TTCvalue % 60) : ':' + (TTCvalue % 60);
            document.getElementById("autoCloseValue").innerHTML = `set&nbsp;for&nbsp;${mins}${secs}&nbsp;minutes`;
        }
        // And make everything visible
        document.getElementById("builtInTTCValue").innerText = Math.floor(TTCvalue / 60);;
        document.getElementById("builtInUnits").style.display = "inline";
        document.getElementById("builtInWarning").style.display = "inline";
        document.getElementById("autoCloseWarning").style.display = "";
    }
}

// Update all elements on HTML page to reflect status
function setElementsFromStatus(status) {
    // If this is called because we are loading the page then status will contain every serverStatus setting.
    // However if this is called because server is notifying us of a status change, then the object contains
    // only those values that have changed. upTime value will always be included, but that is the only one.
    let date = new Date();
    let includeSensitive = (status.includeSensitive === true);
    if (status.timeZone) {
        // Do timezone first, as some other values depend on this
        // for correct time calculation / display.
        let i = status.timeZone.indexOf(';');
        if (i < 0) {
            // No semicolon so POSIX time zone info is missing, tell server the time zone (async);
            setServerTimeZone(status.timeZone);
            tzOptions.timeZone = status.timeZone;
        }
        else {
            tzOptions.timeZone = status.timeZone.substring(0, i);
        }
    }
    for (const [key, value] of Object.entries(status)) {
        switch (key) {
            case "gitRepo":
                gitRepo = value;
                document.getElementById("docsLink").href = "https://github.com/" + gitUser + "/" + gitRepo;
                document.getElementById("contribLink").href = "https://github.com/" + gitUser + "/" + gitRepo + "/graphs/contributors";
                break;
            case "paired":
                if (value) {
                    document.getElementById("unpair").value = "Un-pair HomeKit";
                    document.getElementById("qrcode").style.display = "none";
                    document.getElementById("qr-svg").style.display = "none";
                    document.getElementById("re-pair-info").style.display = "inline-block";
                } else {
                    document.getElementById("unpair").value = "Reset HomeKit";
                    document.getElementById("re-pair-info").style.display = "none";
                    document.getElementById("qrcode").style.display = "inline-block";
                    document.getElementById("qr-svg").style.display = "block";

                }
                break;
            case "upTime":
                document.getElementById(key).innerHTML = msToTime(value);
                date.setTime(Date.now() - value);
                document.getElementById("lastRebootAt").innerHTML = date.toLocaleString(tzFormat, tzOptions);
                break;
            case "GDOSecurityType":
                document.getElementById(key).innerHTML = (value == 1) ? "Sec+" : (value == 2) ? "Sec+&nbsp;2.0" : "Dry&nbsp;Contact";
                document.getElementById("gdosec1").checked = (value == 1);
                document.getElementById("gdosec2").checked = (value == 2);
                document.getElementById("gdodrycontact").checked = (value == 3);
                document.getElementById("builtInTTCrow").style.display = (value == 2) ? "table-row" : "none";
                document.getElementById("lockButton").style.display = (value != 3) ? "inline-block" : "none";
                document.getElementById("doorButton").style.margin = (value != 3) ? "" : "auto"; // auto will center the button
                document.getElementById("lightButton").style.display = (value != 3) ? "inline-block" : "none";
                document.getElementById("lockLightRow").style.display = (value != 3) ? "table-row" : "none";
                document.getElementById("dcOpenClose").disabled = (value == 3);
                document.getElementById("obstFromStatus").disabled = (value == 3);
                document.getElementById("useToggle").disabled = (value != 2);
                document.getElementById("lightHomeKit").disabled = (value == 3);
                document.getElementById("dcDebounceDurationRow").style.opacity = (value == 3) ? 1 : 0.5;
                document.getElementById("dcDebounceDuration").disabled = (value != 3);
                document.getElementById("motionMotion").disabled = (value != 2);
                //document.getElementById("encoderEnabled").disabled = (value != 3);
                document.getElementById("gdoFirmwareRow").style.display = (value == 2) ? "table-row" : "none";
                document.getElementById("wpDisconnectOnTx").disabled = (value != 1);
                toggleEncoderOptions();
                toggleHardwiredBypassRow();
                toggleProtectSensitive();
                break;
            case "pinBasedObst":
                document.getElementById(key).innerHTML = (value == true) ? "&nbsp;(Pin-based)" : "&nbsp;(Message)";
                break;
            case "garageSec1Emulated":
                document.getElementById("sec1emulation").style.display = (value == true) ? "" : "none";
                break;
            case "deviceName":
                document.getElementById(key).textContent = value;
                document.title = value;
                document.getElementById("newDeviceName").placeholder = value;
                let mdnsName = makeRfc1123(value) + ".local";
                document.getElementById("mdnsName").textContent = mdnsName;
                break;
            case "userName":
                document.getElementById("newUserName").placeholder = value;
                break;
            case "passwordRequired":
                document.getElementById("pwreq").checked = value;
                toggleProtectSensitive();
                break;
            case "protectSensitive":
                document.getElementById(key).checked = value;
                toggleProtectSensitive();
                break;
            case "LEDidle":
                document.getElementById("LEDidle0").checked = (value == 0) ? true : false;
                document.getElementById("LEDidle1").checked = (value == 1) ? true : false;
                document.getElementById("LEDidle2").checked = (value == 2) ? true : false;
                break;
            case "rebootSeconds":
                document.getElementById("rebootHours").value = value / 60 / 60;
                break;
            case "TTCseconds":
                document.getElementById(key).value = (value <= 10) ? value : (value <= 20) ? (value - 10) / 5 + 10 : 21;
                if (value > 0) {
                    document.getElementById("TTCsecondsValue").innerText = value;
                    document.getElementById("TTCunits").style.display = "inline";
                } else {
                    document.getElementById("TTCsecondsValue").innerText = "Off";
                    document.getElementById("TTCunits").style.display = "none";
                }
                document.getElementById("TTCwarning").style.display = (value < 5) ? "inline" : "none";
                break;
            case "builtInTTC":
                document.getElementById(key).value = (value <= 600) ? value / 60 : (value <= 3600) ? (value - 600) / 300 + 10 : 20;
                // We have to use global serverStatus rather than local status as local one only contains
                // values to be updated... which may not include the other built-in TTC values
                showTTCwarning(value, serverStatus.builtInTTCremaining, serverStatus.builtInTTChold);
                break;
            case "builtInTTCremaining":
                if (!includeSensitive) {
                    // the content of 'value' will be out-of-date as it will not be updated from server
                    showTTCwarning(0, value, serverStatus.builtInTTChold);
                }
                else {
                    showTTCwarning(serverStatus.builtInTTC, value, serverStatus.builtInTTChold);
                }
                break;
            case "builtInTTChold":
                if (!includeSensitive) {
                    // the content of 'value' will be out-of-date as it will not be updated from server
                    showTTCwarning(0, serverStatus.builtInTTCremaining, value);
                }
                else {
                    showTTCwarning(serverStatus.builtInTTC, serverStatus.builtInTTCremaining, value);
                }
                break;
            case "occupancyDuration":
                let mins = value / 60;
                document.getElementById(key).value = (mins <= 10) ? mins : (mins <= 32) ? (mins - 10) / 5 + 10 : 0;
                if (mins > 0) {
                    document.getElementById("occupancyValue").innerHTML = mins;
                    document.getElementById("occupancyUnits").style.display = "inline";
                }
                else {
                    document.getElementById("occupancyValue").innerHTML = "Off";
                    document.getElementById("occupancyUnits").style.display = "none";
                }
                document.getElementById("trOccupancyDuration").style.display = "table-row";
                break;
            case "distanceSensor":
                document.getElementById("vehicleRow").style.display = (value) ? "table-row" : "none";
                document.getElementById("vehicleSetting").style.display = (value) ? "table-row" : "none";
                document.getElementById("vehicleSettingsSpacer").style.display = (value) ? "table-row" : "none";
                setVehicleConfigVisibility(value);
                break;
            case "vehicleThreshold":
                document.getElementById(key).value = value;
                document.getElementById("vehicleThresholdCM").innerHTML = value;
                document.getElementById("vehicleThresholdInch").innerHTML = Math.round(value / .254) / 10;
                break;
            case "vehicleDist":
                document.getElementById(key).innerHTML = value;
                document.getElementById("vehicleDistInch").innerHTML = Math.round(value / .254) / 10;
                break;
            case "laserEnabled":
                document.getElementById(key).checked = value;
                document.getElementById("laserSetting").style.display = (serverStatus.distanceSensor) ? "table-row" : "none";
                document.getElementById("laserOnDoorOpenRow").style.display = (serverStatus.distanceSensor) ? "table-row" : "none";
                document.getElementById("laserButton").style.display = (value) ? "inline-block" : "none";
                document.getElementById("laserHomeKit").disabled = !value;
                document.getElementById("laserOnDoorOpen").disabled = !value;
                document.getElementById("parkAssist").style.display = (value) ? "table-row" : "none";
                break;
            case "homespanCLI":
                document.getElementById(key).checked = value;
                document.getElementById("homespanSetting").style.display = "table-row";
                break;
            case "lightHomeKit":
                document.getElementById(key).checked = value;
                document.getElementById("homekitLightRow").style.display = "table-row";
                break;
            case "motionHomeKit":
                document.getElementById(key).checked = value;
                document.getElementById("homekitMotionRow").style.display = "table-row";
                break;
            case "stopDoorHomeKit":
                document.getElementById(key).checked = value;
                document.getElementById("homekitStopDoorRow").style.display = "table-row";
                break;
            case "vehicleHomeKit":
                document.getElementById(key).checked = value;
                setVehicleSensorOptionState(value);
                break;
            case "laserHomeKit":
            case "laserOnDoorOpen":
            case "useToggle":
            case "obstFromStatus":
            case "reverseOnStop":
                document.getElementById(key).checked = value;
                break;
            case "wpDisconnectOnTx":
                document.getElementById(key).checked = value;
                document.getElementById("wpDisconnectOnTxRow").style.display = "table-row";
                break;
            case "dcOpenClose":
                document.getElementById(key).checked = value;
                toggleHardwiredBypassRow();
                break;
            case "dcBypassTTC":
                document.getElementById(key).checked = value;
                toggleHardwiredBypassRow();
                break;
            case "encoderEnabled":
                document.getElementById(key).checked = value;
                document.getElementById("encoderRow").style.display = "table-row";
                document.getElementById("encoderReversedRow").style.display = "table-row";
                document.getElementById("encStepsRow").style.display = "table-row";
                toggleEncoderOptions();
                break;
            case "encoderReversed":
                document.getElementById(key).checked = value;
                break;
            case "encSteps":
                document.getElementById(key).innerHTML = value;
                break;
            case "vehicleOccupancyHomeKit":
            case "vehicleArrivingHomeKit":
            case "vehicleDepartingHomeKit":
                document.getElementById(key).checked = value;
                break;
            case "TTClight":
                document.getElementById(key).checked = value;
                document.getElementById("TTCwarning2").style.display = (value) ? "none" : "inline";
                break;
            case "TTCsound":
                document.getElementById("TTCsoundRow").style.display = "table-row";
                document.getElementById(key).checked = value;
                document.getElementById("TTCwarning3").style.display = (value) ? "none" : "inline";
                break;
            case "assistDuration":
                document.getElementById(key).value = value;
                if (value > 0) {
                    document.getElementById("assistValue").innerHTML = value;
                    document.getElementById("assistUnits").style.display = "inline";
                } else {
                    document.getElementById("assistValue").innerHTML = "Off";
                    document.getElementById("assistUnits").style.display = "none";
                }
                break;
            case "dcDebounceDuration":
                document.getElementById(key).value = value;
                document.getElementById("dcDebounceValue").innerHTML = value;
                break;
            case "firmwareVersion":
                document.getElementById(key).innerHTML = value;
                document.getElementById("firmwareVersion2").innerHTML = value;
                break;
            case "wifiPhyMode":
                document.getElementById("trWifiPhyMode").style.display = "table-row";
                document.getElementById("wifiPhyMode0").checked = (value == 0) ? true : false;
                document.getElementById("wifiPhyMode1").checked = (value == 1) ? true : false;
                document.getElementById("wifiPhyMode2").checked = (value == 2) ? true : false;
                document.getElementById("wifiPhyMode3").checked = (value == 3) ? true : false;
                // Using wifiPhyMode as proxy for ESP8266... will not be sent by ESP32
                isESP8266 = true;
                rebootSeconds = 15;
                break;
            case "wifiPower":
                document.getElementById("trWifiPower").style.display = "table-row";
                document.getElementById(key).value = value;
                document.getElementById("wifiPowerValue").innerHTML = value;
                break;
            case "lockedAP":
                document.getElementById("lockedAP").style.display = (value) ? "table" : "none";
                break;
            case "accessoryID":
                document.getElementById("trAccessoryID").style.display = "table-row";
                document.getElementById(key).innerHTML = value;
                break;
            case "clients":
                document.getElementById(key).innerHTML = (value > 0) ? `Yes (${value})` : 'No';
                break;
            case "localIP":
                document.getElementById(key).innerHTML = value;
                document.getElementById("IPaddress").placeholder = value;
                break;
            case "ipv6Addresses":
                document.getElementById("trEnableIPv6").style.display = "table-row";
                document.getElementById(key).innerHTML = value.split(',').join('\n');
                break;
            case "subnetMask":
                document.getElementById(key).innerHTML = value;
                document.getElementById("IPnetmask").placeholder = value;
                break;
            case "gatewayIP":
                document.getElementById(key).innerHTML = value;
                document.getElementById("IPgateway").placeholder = value;
                break;
            case "nameserverIP":
                document.getElementById("IPnameserver").placeholder = value;
                break;
            case "staticIP":
                document.getElementById(key).checked = value;
                document.getElementById("staticIPtable").style.display = (value) ? "table" : "none";
                break;
            case "syslogIP":
                document.getElementById(key).innerHTML = value;
                document.getElementById("syslogIP").placeholder = value;
                break;
            case "syslogPort":
                document.getElementById(key).innerHTML = value;
                document.getElementById("syslogPort").placeholder = value;
                break;
            case "syslogFacility":
                document.getElementById(key).value = value;
                break;
            case "syslogEn":
                document.getElementById(key).checked = value;
                document.getElementById("syslogTable").style.display = (value) ? "table" : "none";
                break;
            case "logLevel":
                document.getElementById("logLevel0").checked = (value == 0) ? true : false;
                document.getElementById("logLevel1").checked = (value == 1) ? true : false;
                document.getElementById("logLevel2").checked = (value == 2) ? true : false;
                document.getElementById("logLevel3").checked = (value == 3) ? true : false;
                document.getElementById("logLevel4").checked = (value == 4) ? true : false;
                document.getElementById("logLevel5").checked = (value == 5) ? true : false;
                break;
            case "enableNTP":
                document.getElementById(key).checked = value;
                document.getElementById("ntpServerRow").style.opacity = (value) ? 1 : 0.5;
                document.getElementById("ntpServer").disabled = !value;
                document.getElementById("timeZoneRow").style.opacity = (value) ? 1 : 0.5;
                document.getElementById("timeZoneInput").disabled = !value;
                break;
            case "ntpServer":
                document.getElementById(key).placeholder = value;
                break;
            case "enableIPv6":
                document.getElementById(key).checked = value;
                document.getElementById("ipv6Row").style.display = (value) ? "table-row" : "none";
                break;
            case "timeZone":
                // Ignore (handled before switch statement)
                break;
            case "doorUpdateAt":
                date.setTime(Date.now() - value);
                // if value equals upTime then server does not know last door update time
                document.getElementById(key).innerHTML = (status.upTime == value) ? "Unknown" : date.toLocaleString(tzFormat, tzOptions);
                break;
            case "doorOpenAt":
            case "doorCloseAt":
                date.setTime(Date.now() - value);
                // if value equals upTime then server does not know last door open/close time
                document.getElementById(key).innerHTML = (status.upTime == value) ? "" : date.toLocaleString(tzFormat, tzOptions);
                break;
            case "serverTime":
                date.setTime(value * 1000);
                console.log(`Server time: ${date.toLocaleString(tzFormat, tzOptions)}`);
                break;
            case "motionTriggers":
                setMotionTriggers(value);
                break;
            case "garageLightOn":
                {
                    let button = document.getElementById("lightButton");
                    if (!includeSensitive) {
                        // the content of 'value' will be out-of-date as it will not be updated from server
                        document.getElementById(key).innerHTML = 'Auth required';
                        button.value = "Light";
                        button.disabled = true;
                    }
                    else {
                        document.getElementById(key).innerHTML = capitalizeFirstLetter(value);
                        button.value = (value == false) ? "Light On" : "Light Off";
                        button.disabled = false;
                    }
                }
                break;
            case "encDoorPosition":
                if (value > 0 && value < 100) {
                    document.getElementById("ttcActive").innerHTML = `&nbsp;${value}%`;
                    document.getElementById("ttcActive").style.display = "";
                } else {
                    document.getElementById("ttcActive").style.display = "none";
                }
                break;
            case "garageDoorState":
                {
                    let button = document.getElementById("doorButton");
                    if (!includeSensitive) {
                        // the content of 'value' will be out-of-date as it will not be updated from server
                        document.getElementById(key).innerHTML = 'Auth required';
                        button.value = "Door";
                        button.disabled = true;
                    }
                    else {
                        document.getElementById(key).innerHTML = capitalizeFirstLetter(value);
                        // We have to use global serverStatus rather than local status, as local one only contains values
                        // to be updated... which may not include ttcActive
                        if (serverStatus.ttcActive) {
                            button.value = "Cancel Close";
                        } else {
                            button.value = (value == "Closed" || value == "Closing") ? "Open Door" : "Close Door";
                        }
                        button.disabled = false;
                    }
                }
                break;
            case "garageLockState":
                {
                    let button = document.getElementById("lockButton");
                    if (!includeSensitive) {
                        // the content of 'value' will be out-of-date as it will not be updated from server
                        document.getElementById(key).innerHTML = 'Auth required';
                        button.value = "Lock";
                        button.disabled = true;
                        break;
                    }
                    else {
                        document.getElementById(key).innerHTML = capitalizeFirstLetter(value);
                        button.value = (value == "Enabled") ? "Disable Remotes" : "Enable Remotes";
                        button.disabled = false;
                    }
                }
                break;
            case "garageObstructed":
            case "garageMotion":
                if (!includeSensitive) {
                    // the content of 'value' will be out-of-date as it will not be updated from server
                    document.getElementById(key).innerHTML = 'Auth required';
                } else {
                    document.getElementById(key).innerHTML = capitalizeFirstLetter(value);
                }
                break;
            case "manuallyOperated":
                // the content of 'value' may be out-of-date if it is not updated from server
                document.getElementById(key).style.display = (includeSensitive && value == true) ? "" : "none";
                break;
            case "ttcActive":
                {
                    let button = document.getElementById("doorButton");
                    if (includeSensitive) {
                        if (value) {
                            document.getElementById("garageDoorState").innerHTML = "Closing";
                            document.getElementById(key).innerHTML = `&nbsp;in&nbsp;${value}`;
                            document.getElementById(key).style.display = "";
                            button.value = "Cancel Close";
                            button.disabled = false;
                        }
                        else {
                            document.getElementById(key).style.display = "none";
                            // We have to use global serverStatus rather than local status, as local one only contains values
                            // to be updated... which may not include garageDoorState
                            state = capitalizeFirstLetter(serverStatus.garageDoorState ? serverStatus.garageDoorState : "Closing");
                            document.getElementById("garageDoorState").innerHTML = state;
                            button.value = (state == "Closed" || state == "Closing") ? "Open Door" : "Close Door";
                            button.disabled = false;
                        }
                    }
                    else {
                        document.getElementById(key).innerHTML = 'Auth required';
                        button.value = "Door";
                        button.disabled = true;
                    }
                }
                break;
            case "assistLaser":
                {
                    let button = document.getElementById("laserButton");
                    if (!includeSensitive) {
                        // The laser state may be out-of-date if it is not updated from server
                        button.value = "Laser";
                        button.disabled = true;
                    }
                    else {
                        button.value = (value == false) ? "Laser On" : "Laser Off";
                        button.disabled = false;
                    }
                }
                break;
            case "minStack":
                document.getElementById("tdStack").style.display = "table-cell";
                document.getElementById(key).innerHTML = value;
                break;
            case "minHomeSpanStack":
                document.getElementById("tdHomeSpanStack").style.display = "table-cell";
                document.getElementById(key).innerHTML = value;
                break;
            case "maxAllocHeap":
                document.getElementById("tdMaxAlloc").style.display = "table-cell";
                document.getElementById(key).innerHTML = value;
                break;
            case "qrPayload":
                showQrCode(value);
                break;
            case "batteryState":
                document.getElementById("secPlus2Row").style.display = "table-row";
                document.getElementById(key).innerHTML = (value == 6) ? "Charging" : (value == 8) ? "Fully&nbsp;Charged" : "Unknown";
                break;
            case "openDuration":
                document.getElementById(key).innerHTML = value + "&nbsp;Seconds";
                break;
            case "closeDuration":
                document.getElementById(key).innerHTML = value + "&nbsp;Seconds";
                break;

            case "includeSensitive":
                document.getElementById("lightButton").disabled = !value;
                document.getElementById("doorButton").disabled = !value;
                document.getElementById("lockButton").disabled = !value;
                document.getElementById("laserButton").disabled = !value;
                break;
            case "freeIramHeap":
            case "webRequests":
            case "webMaxResponseTime":
            case "openHistory":
            case "closeHistory":
            case "manufacturer":
            case "model":
                // No-op: Not displayed in UI
                break;
            default:
                try {
                    if (setGDOcmds[key] == undefined) {
                        // Only try and set if the key is not a setGDO command
                        document.getElementById(key).innerHTML = value;
                    }
                } catch (error) {
                    console.warn(`Server sent unrecognized status: ${key} : ${value}`);
                }
        }
    }
}

// checkStatus is called once on page load to retrieve status from the server...
async function checkStatus() {
    // clean up any awaiting timeouts...
    clearTimeout(checkHeartbeat);
    while (delayStatusFn.length) clearTimeout(delayStatusFn.pop());

    loaderElem.style.visibility = "visible";
    console.log("Start loading server logs and status");

    function checkCondition(condition) {
        return new Promise((resolve, reject) => {
            if (condition) {
                // If the condition is true, resolve the Promise
                resolve("Operation successful!");
            } else {
                // If the condition is false, reject the Promise
                reject("Operation failed: condition not met.");
            }
        });
    }

    Promise.allSettled([
        fetch("status.json", { method: "GET", headers: { 'X-API-Key': passwordHash } })
            .then((response) => {
                if (!response.ok || response.status !== 200) {
                    throw new Error(`HTTP error: ${response.status}`);
                } else {
                    return response.text();
                }
            })
            .then((text) => {
                try {
                    serverStatus = JSON.parse(text);
                    console.log(serverStatus);
                } catch (error) {
                    console.error(`Error parsing status JSON: ${error}`);
                    console.log(`Status text: ${text}`);
                }
                serverStatus = { ...serverStatus, ...setGDOcmds }; // merge-in setGDO command constants
                // Add letter 'v' to front of returned firmware version.
                // Hack because firmware uses v0.0.0 and 0.0.0 for different purposes.
                serverStatus.firmwareVersion = "v" + serverStatus.firmwareVersion;
                setElementsFromStatus(serverStatus);
                checkVersion(); // call this only after we have retrieved status from server
            })
            .catch((error) => {
                console.warn(`Promise rejection error fetching status from RATGDO, try again in 5 seconds: ${error}`);
                delayStatusFn.push(setTimeout(checkStatus, 5000));
            }),

        checkCondition((!evtSource || evtSource.readyState == 2))
            .then((text) => {
                fetch("rest/events/subscribe?id=" + clientUUID, { method: "GET", headers: { 'X-API-Key': passwordHash } })
                    .then((response) => {
                        if (!response.ok || response.status !== 200) {
                            throw new Error(`HTTP error: ${response.status}`);
                        } else {
                            return response.text();
                        }
                    })
                    .then((text) => {
                        const evtUrl = text + '?id=' + clientUUID;
                        console.log(`Register for server sent events at ${evtUrl}`);
                        evtSource = new EventSource(evtUrl);
                        evtSource.addEventListener("message", (event) => {
                            //console.log(`Message received: ${event.data}`);
                            clearTimeout(checkHeartbeat);
                            checkHeartbeat = setTimeout(() => {
                                // if no message received since last check then close connection and try again.
                                console.log(`SSE timeout, no message received in 30 seconds. Last upTime: ${serverStatus.upTime} (${msToTime(serverStatus.upTime)})`);
                                evtSource.close();
                                delayStatusFn.push(setTimeout(checkStatus, 1000));
                            }, 30000);
                            try {
                                var msgJson = JSON.parse(event.data);
                                serverStatus = { ...serverStatus, ...msgJson };
                                // Update the HTML for those values that were present in the message...
                                setElementsFromStatus(msgJson);
                            } catch {
                                console.warn(`Error parsing JSON: ${event.data}`);
                            }
                        });
                        evtSource.addEventListener("logger", (event) => {
                            console.log(event.data);
                        });
                        evtSource.addEventListener("uploadStatus", (event) => {
                            //console.log(event.data);
                            let msgJson = JSON.parse(event.data);
                            let spanPercent = document.getElementById("updatePercent");
                            spanPercent.style.display = 'initial';
                            spanPercent.innerHTML = msgJson.uploadPercent.toString() + '%&nbsp';
                        });
                        evtSource.addEventListener("error", (event) => {
                            // If an error occurs close the connection, then wait 5 seconds and try again.
                            console.warn(`SSE error while attempting to connect to ${evtSource.url}`);
                            evtSource.close();
                            delayStatusFn.push(setTimeout(checkStatus, 5000));
                        });

                    })
                    .catch((error) => {
                        console.warn(`Error registering for Server Sent Events, RC: ${error}`);
                    });
            })
            .catch((error) => {
                console.log(`SSE already setup at ${evtSource.url}, State: ${evtSource.readyState}`);
            }),
    ])
        .then((results) => {
            // Once all loaded reset the progress indicator
            loaderElem.style.visibility = "hidden";
            // console.log(results);
        });

    return;
};

// Displays a series of dot-dot-dots into an element's innerHTML to give
// user some reassurance of activity.  Used during firmware update.
function dotDotDot(elem) {
    var i = 0;
    var dots = ".";
    return setInterval(() => {
        if (i++ % 20) {
            dots = dots + ".";
        } else {
            dots = ".";
        }
        elem.innerHTML = dots;
    }, 500);
}

async function checkVersion(progress = "dotdot1") {
    const versionElem = document.getElementById("newversion");
    const versionElem2 = document.getElementById("newversion2");
    var msg = "Checking";
    versionElem.innerHTML = msg;
    versionElem2.innerHTML = msg;
    const spanDots = document.getElementById(progress);
    const aniDots = dotDotDot(spanDots);
    const response = await fetch("https://api.github.com/repos/" + gitUser + "/" + gitRepo + "/releases", {
        method: "GET",
        cache: "no-cache",
        redirect: "follow"
    });
    const releases = await response.json();
    if (response.status !== 200) {
        // We have probably hit the GitHub API rate limits (60 per hour for non-authenticated)
        versionElem.innerHTML = "";
        versionElem2.innerHTML = "";
        console.warn("Error retrieving status from GitHub" + releases.message);
        return;
    }

    // make sure we have newest release first
    let prerelease = document.getElementById("prerelease").checked;
    const latest = releases
        .sort((a, b) => {
            return Date.parse(b.created_at) - Date.parse(a.created_at);
        })
        .find((obj) => {
            // if prerelease allowed, select first object.  Else select first object that not a prerelease.
            return (prerelease || !obj.prerelease);
        });
    serverStatus.latestVersion = latest;
    if (latest) {
        console.log("Newest version: " + latest.tag_name);
        const asset = latest.assets.find((obj) => {
            if (gitRepo == "homekit-ratgdo32") {
                return (obj.content_type === "application/octet-stream") && (obj.name.startsWith(gitRepo) && (obj.name.includes("firmware")));
            } else {
                return (obj.content_type === "application/octet-stream") && (obj.name.startsWith(gitRepo));
            }
        });
        if (latest?.body) {
            document.getElementById("firmwareDescription").innerHTML = marked.parse(latest.body);
        }
        if (asset?.name) {
            serverStatus.downloadURL = "https://ratgdo.github.io/" + gitRepo + "/firmware/" + asset.name;
            msg = "You have newest release";
            if (serverStatus.firmwareVersion?.localeCompare(latest.tag_name, undefined, { numeric: true }) < 0) {
                // Newest version at GitHub is greater from that installed
                msg = "Update available  (" + latest.tag_name + ")";
            }
        } else {
            console.warn("No firmware matching CPU architecture found");
            serverStatus.downloadURL = undefined;
            msg = "No firmware found";
        }
    }
    else {
        console.log("No firmware found");
        serverStatus.downloadURL = undefined;
        msg = "No firmware found";
    }
    clearInterval(aniDots);
    spanDots.innerHTML = "";
    versionElem.innerHTML = msg;
    versionElem2.innerHTML = (latest?.tag_name) ? latest.tag_name : msg;
}

// repurposes the myModal <div> to display a countdown timer
// from N seconds to zero, at end of which the page is reloaded.
// Used at end of firmware update or on reboot request.
function countdown(secs, msg) {
    // we are counting down to a reload... so clear heartbeat timeout check.
    clearTimeout(checkHeartbeat);
    const spanDots = document.getElementById("dotdot3");
    document.getElementById("modalTitle").innerHTML = "";
    document.getElementById("updateMsg").innerHTML = msg;
    if (document.getElementById("updateDialog")) {
        document.getElementById("updateDialog").style.display = "none";
        document.getElementById("modalClose").style.display = 'none';
    }
    document.getElementById("updatePercent").style.display = 'none';
    document.getElementById("myModal").style.display = 'block';
    document.getElementById("updateDotDot").style.display = "block";
    spanDots.innerHTML = "";
    var seconds = secs;
    spanDots.innerHTML = seconds;
    var countdown = setInterval(() => {
        if (seconds-- === 0) {
            clearInterval(countdown);
            location.href = "/";
            return;
        } else {
            spanDots.innerHTML = seconds;
        }
    }, 1000);
}

async function showUpdateDialog() {
    document.getElementById("myModal").style.display = 'block';
}

// Handles request to update server firmware from either GitHub (default) or from
// a user provided file.
async function firmwareUpdate(github = true) {
    const inputElem = document.querySelector('input[type="file"]');
    // check that a file name was provided
    if (!github && (inputElem.files.length == 0)) {
        console.log("No file name provided");
        alert("You must select a file to upload.");
        return;
    }
    // check if authenticated, before update
    if (!(await checkAuth() && confirm(`Update firmware from ${github ? 'GitHub' : 'local file'}, are you sure? Do not close browser until complete.`))) {
        return;
    }
    var showRebootMsg = false;
    var rebootMsg = "";
    const spanDots = document.getElementById("dotdot3");
    const aniDots = dotDotDot(spanDots);
    try {
        document.getElementById("updateDialog").style.display = "none";
        document.getElementById("updateMsg").innerHTML = "Do not close browser until update completes. Device will reboot when complete.<br><br>Uploading...";
        document.getElementById("updateDotDot").style.display = "block";
        let bin;
        let binMD5;
        let expectedMD5;
        if (github) {
            if (!serverStatus.latestVersion) {
                console.log("Cannot download firmware, latest version unknown");
                alert("Firmware version at GitHub is unknown, cannot update directly from GitHub.");
                return;
            }
            console.log("Download firmware from: " + serverStatus.downloadURL);
            document.getElementById("updateMsg").innerHTML = "Do not close browser until update completes. Device will reboot when complete.<br><br>Downloading from GitHub...";
            // For GitHub we will check integrity of downloaded file with MD5 hash.
            const regex = /\.bin$/;
            let response = await fetch(serverStatus.downloadURL.replace(regex, ".md5"), {
                method: "GET",
                cache: "no-cache",
                redirect: "follow",
                headers: {
                    "Accept": "text/plain",
                },
            });
            if (response.status != 200) {
                if (confirm("Firmware MD5 checksum file not found on GitHub. Continue update process anyway?")) {
                    console.log("Firmware MD5 checksum file missing, user requested continue anyway.");
                    expectedMD5 = "";
                } else {
                    console.log(`Firmware update canceled as MD5 checksum file missing`);
                    return;
                }
            }
            else {
                expectedMD5 = (await response.text()).trim().toLowerCase();
                console.log(`Expected firmware MD5: ${expectedMD5}`);
            }
            response = await fetch(serverStatus.downloadURL, {
                method: "GET",
                cache: "no-cache",
                redirect: "follow",
                headers: {
                    "Accept": "application/octet-stream",
                },
            });
            bin = await response.arrayBuffer();
            binMD5 = MD5(new Uint8Array(bin));
            if ((expectedMD5 != "") && (expectedMD5 != binMD5)) {
                console.log(`Firmware MD5: ${binMD5}`);
                alert("Received firmware MD5 does not match expected MD5. Firmware update aborted.");
                return;
            }
        } else {
            // For local filesystem we will not require a MD5 checksum file check.
            bin = await inputElem.files[0].arrayBuffer();
            binMD5 = MD5(new Uint8Array(bin));
        }
        console.log(`Firmware upload size: ${bin.byteLength}`);
        console.log(`Firmware MD5: ${binMD5}`);
        // Tell server we are about to upload new firmware and its MD5 hash
        await setGDO("updateUnderway", JSON.stringify({
            md5: binMD5,
            size: bin.byteLength,
            uuid: clientUUID
        }));
        document.getElementById("updateMsg").innerHTML = "Do not close browser until update completes. Device will reboot when complete.<br><br>Uploading...";
        // Set initial percentage to zero
        let spanPercent = document.getElementById("updatePercent");
        spanPercent.style.display = 'initial';
        spanPercent.innerHTML = '00%&nbsp';
        // Upload the file
        const formData = new FormData();
        formData.append("content", new Blob([bin]));
        var response = await fetch(`update?action=update&size=${bin.byteLength}&md5=${binMD5}`, {
            method: "POST",
            body: formData,
            headers: { 'X-API-Key': passwordHash }
        });
        showRebootMsg = true;
        if (response.status !== 200) {
            rebootMsg = await response.text();
            console.error(`Firmware upload error: ${rebootMsg}`);
            if (rebootMsg === "Not Enough Space") {
                alert(`Firmware is too large for the OTA partition. You may be able to install the firmware by USB serial port, see README.md at https://github.com/${gitUser}/${gitRepo}/blob/main/README.md#upgrade-failures`);
                showRebootMsg = false;
                location.href = "/";
                return;
            }
            if (confirm(`Firmware upload error: ${rebootMsg} Existing firmware not replaced. Proceed to reboot device? NOTE: Reboot is required to re-enable HomeKit services.`)) {
                rebootRATGDO(false);
            }
            else {
                showRebootMsg = false;
                location.href = "/";
            }
            return;
        }
        // Upload and verify succeeded, so reboot...
        rebootRATGDO(false);
        rebootMsg = "Update complete...";
    }
    finally {
        clearInterval(aniDots);
        if (showRebootMsg) {
            // Additional 10 seconds for ESP8266 new firmware copy on first boot.
            countdown((isESP8266) ? rebootSeconds + 10 : rebootSeconds, rebootMsg + "<br>RATGDO device rebooting...&nbsp;");
        } else {
            document.getElementById("updateDotDot").style.display = "none";
            document.getElementById("updateDialog").style.display = "block";
        }
    }
}

async function rebootRATGDO(dialog = true) {
    if (dialog) {
        let txt = "Reboot RATGDO, are you sure?";
        if (!confirm(txt)) return;
    }
    var response = await fetch("reboot", {
        method: "POST",
    });
    if (response.status !== 200) {
        console.warn("Error attempting to reboot RATGDO");
        return;
    }
    if (dialog) countdown(rebootSeconds, "RATGDO device rebooting...&nbsp;");
}

async function unpairRATGDO() {
    // check if authenticated, before update
    if (!(await checkAuth() && confirm('Pair to new HomeKit, are you sure?'))) {
        return false;
    }
    loaderElem.style.visibility = "visible";
    var response = await fetch("reset", {
        method: "POST", headers: { 'X-API-Key': passwordHash }
    });
    loaderElem.style.visibility = "hidden";
    if (response.status !== 200) {
        console.warn("Error attempting to unpair and reboot RATGDO");
        return;
    }
    countdown(rebootSeconds, "RATGO un-pairing and rebooting...&nbsp;");
}

async function promptPassword() {
    if (serverStatus?.passwordRequired && passwordHash === undefined) {
        const password = await new Promise((resolve) => {
            const modal = document.getElementById("passwordModal");
            const form = document.getElementById("passwordForm");
            const username = document.getElementById("authUsername");
            const input = document.getElementById("authPassword");
            const cancel = document.getElementById("passwordCancel");
            const finish = (value) => {
                form.removeEventListener("submit", submit);
                username.removeEventListener("keydown", submitOnEnter);
                input.removeEventListener("keydown", submitOnEnter);
                cancel.removeEventListener("click", cancelPassword);
                modal.style.display = "none";
                username.value = "";
                input.value = "";
                resolve(value);
            };
            const submit = (event) => {
                event.preventDefault();
                finish({ username: username.value, password: input.value });
            };
            const submitOnEnter = (event) => {
                if (event.key === "Enter") {
                    event.preventDefault();
                    submit(event);
                }
            };
            const cancelPassword = () => finish(null);

            form.addEventListener("submit", submit);
            username.addEventListener("keydown", submitOnEnter);
            input.addEventListener("keydown", submitOnEnter);
            cancel.addEventListener("click", cancelPassword);
            username.value = serverStatus.userName || "admin";
            modal.style.display = "block";
            input.focus();
        });
        if (password === null) {
            console.warn("User cancelled password dialog");
            return false;
        }
        // MD5() function expects a Uint8Array typed ArrayBuffer...
        passwordHash = MD5((new TextEncoder).encode(password.username + ":" + www_realm + ":" + password.password));
    }
    return true;
}

async function checkAuth(loader = true) {
    let auth = false;
    let prompt = (serverStatus?.passwordRequired && passwordHash === undefined);
    if (await promptPassword()) {
        if (loader) loaderElem.style.visibility = "visible";
        let response = await fetch("auth", { method: "GET", headers: { 'X-API-Key': passwordHash } });
        if (loader) loaderElem.style.visibility = "hidden";
        // Give browser a moment to actually hide the spinner...
        await new Promise(r => setTimeout(r, 50));
        if (response.status == 200) {
            auth = true;
        }
        else if (response.status == 401) {
            console.warn("401 Not Authenticated");
        }
        else if (response.status == 403) {
            console.warn("403 Forbidden, authentication failed");
            passwordHash = undefined;
            if (prompt) alert("Authentication failed, please try again.");
        }
        else {
            console.warn(`Unexpected response from server: ${response.status}`);
        }
    }
    return auth;
}

async function setGDO(...args) {
    try {
        // check if authenticated, before post to setgdo, prevents timeout of dialog due to AbortSignal
        loaderElem.style.visibility = "visible";
        if (!await checkAuth(false)) {
            loaderElem.style.visibility = "hidden";
            console.warn("Authentication failed in setGDO");
            return false;
        }
        const formData = new FormData();
        for (let i = 0; i < args.length; i = i + 2) {
            // Only transmit setting if value has changed
            if (args[i] == "credentials") {
                console.log(`Key: ${args[i]}, Current Value: REDACTED`);
            } else {
                console.log(`Key: ${args[i]}, Current Value: ${serverStatus[args[i]]}`);
            }
            if ((serverStatus[args[i]] != undefined) && (serverStatus[args[i]] != args[i + 1])) {
                console.log(`Set: ${args[i]} to: ${args[i + 1]}`);
                formData.append(args[i], args[i + 1]);
                // Local copy of server status will be updated when server later reports status.
                // serverStatus[args[i]] = args[i + 1];
            }
        }
        if (Array.from(formData.keys()).length > 0) {
            var response = await fetch("setgdo", {
                method: "POST",
                body: formData,
                signal: AbortSignal.timeout(2000),
                headers: { 'X-API-Key': passwordHash }
            });
            if (response.status !== 200) {
                console.warn("Error setting RATGDO state");
                return false;
            }
            else {
                const result = await response.text();
                if (result.includes('Reboot')) {
                    console.log('Server settings saved, reboot required');
                    return true;
                }
                return false;
            }
        }
        else {
            console.log('setGDO: No values changed');
            return false;
        }
    }
    catch (err) {
        if (err.name === "TimeoutError") {
            console.error("Timeout: It took more than 5 seconds to get the result!");
        } else if (err.name === "AbortError") {
            console.error("Fetch aborted by user action (browser stop button, closing tab, etc.");
        } else if (err.name === "TypeError") {
            console.error("AbortSignal.timeout() method is not supported");
        } else {
            // A network error, or some other problem.
            console.error(`Error: type: ${err.name}, message: ${err.message}`);
        }
    }
    finally {
        loaderElem.style.visibility = "hidden";
    }
    return false;
}

async function changePassword() {
    // newPW defined in index.html
    if (newPW.value === "") {
        alert("New password cannot be blank");
        return;
    }
    if (newPW.value !== confirmPW.value) {
        alert("Passwords do not match");
        return;
    }
    let www_username = document.getElementById("newUserName").value.substring(0, 30);
    if (www_username.length == 0) www_username = serverStatus.userName ?? "admin";
    // MD5() function expects a Uint8Array typed ArrayBuffer...
    let newHash = MD5((new TextEncoder).encode(www_username + ":" + www_realm + ":" + newPW.value));
    console.log("Set new credentials");
    await setGDO("credentials", JSON.stringify({
        username: www_username,
        credentials: newHash,
        password: newPW.value
    }));
    clearTimeout(checkHeartbeat);
    // On success, go to home page.
    // User will have to re-authenticate to get back to settings.
    passwordHash = undefined;
    location.href = "/";
    return;
}

function getMotionTriggers() {
    let bitset = 0;
    bitset += (document.getElementById("motionMotion").checked) ? 1 : 0;
    bitset += (document.getElementById("motionObstruction").checked) ? 2 : 0;
    //bitset += (document.getElementById("motionLight").checked) ? 4 : 0;
    //bitset += (document.getElementById("motionDoor").checked) ? 8 : 0;
    //bitset += (document.getElementById("motionLock").checked) ? 16 : 0;
    bitset += (document.getElementById("motionWallPanel").checked) ? 28 : 0;
    return bitset;
}

function setMotionTriggers(bitset) {
    //document.getElementById("motionLabel").style.display = (bitset) ? "table-cell" : "none";
    //document.getElementById("garageMotion").style.display = (bitset) ? "table-cell" : "none";
    document.getElementById("motionMotion").checked = (bitset & 1) ? true : false;
    document.getElementById("motionObstruction").checked = (bitset & 2) ? true : false;
    document.getElementById("motionWallPanel").checked = (bitset & 28) ? true : false;
    // Hide checkbox to trigger motion from wall panel, because not implemented with GDOLIB
    //document.getElementById("motionWallPanelSpan").style.display = "none";
    //document.getElementById("trOccupancyDuration").style.display = (bitset) ? "table-row" : "none";
};

function setVehicleSensorOptionState(enabled) {
    ["vehicleOccupancyHomeKit", "vehicleArrivingHomeKit", "vehicleDepartingHomeKit"].forEach(id => {
        const el = document.getElementById(id);
        if (el) {
            el.disabled = !enabled;
        }
    });
    const row = document.getElementById("vehicleSensorOptions");
    if (row) {
        row.style.opacity = enabled ? "1" : "0.5";
    }
}

function setVehicleConfigVisibility(show) {
    const displayValue = show ? "table-row" : "none";
    document.getElementById("vehicleHomeKitRow").style.display = displayValue;
    document.getElementById("vehicleSensorOptions").style.display = displayValue;
    if (show) {
        setVehicleSensorOptionState(document.getElementById("vehicleHomeKit").checked);
    }
    else {
        setVehicleSensorOptionState(false);
    }
}

function handleVehicleHomeKitToggle(checked) {
    setVehicleSensorOptionState(checked);
}

async function saveSettings() {
    let TTCseconds = Math.max(parseInt(document.getElementById("TTCseconds").value), 0);
    if (isNaN(TTCseconds)) TTCseconds = 0;
    TTCseconds = (TTCseconds <= 10) ? TTCseconds : (TTCseconds <= 20) ? ((TTCseconds - 10) * 5) + 10 : 300;
    let msg = (TTCseconds < 5) ? "WARNING: You have requested a time-to-close delay of less than 5 seconds.\n\n" +
        "This violates US Consumer Product Safety Act Regulations, section 1211.14, unattended operation requirements. " +
        "By selecting a " + TTCseconds + " seconds delay you accept all responsibility and liability for injury or any other loss.\n\n" : "";
    let TTClight = '1';
    if (!document.getElementById("TTClight").checked) {
        TTClight = '0';
        if (msg == "") {
            msg = "WARNING: You have disabled light flashing during time-to-close.\n\n" +
                "This violates US Consumer Product Safety Act Regulations, section 1211.14, unattended operation requirements. " +
                "By disabling light flashing you accept all responsibility and liability for injury or any other loss.\n\n";
        }
        else {
            msg = "WARNING: You have disabled light flashing during time-to-close.\n\n" + msg;
        }
    }
    let TTCsound = '1';
    if (!document.getElementById("TTCsound").checked) {
        TTCsound = '0';
        if (msg == "") {
            msg = "WARNING: You have disabled sound during time-to-close.\n\n" +
                "This violates US Consumer Product Safety Act Regulations, section 1211.14, unattended operation requirements. " +
                "By disabling sound you accept all responsibility and liability for injury or any other loss.\n\n";
        }
        else {
            msg = "WARNING: You have disabled sound during time-to-close.\n\n" + msg;
        }
    }
    let builtInTTC = Math.max(parseInt(document.getElementById("builtInTTC").value), 0);
    if (isNaN(builtInTTC)) builtInTTC = 0;
    builtInTTC = (builtInTTC <= 10) ? builtInTTC * 60 :
        (builtInTTC <= 20) ? ((builtInTTC - 10) * 300) + 600 : 3600;

    if (!confirm(msg + 'Save Settings. Reboot may be required, are you sure?')) {
        return;
    }
    const gdoSec = (document.getElementById("gdosec1").checked) ? '1'
        : (document.getElementById("gdosec2").checked) ? '2' : '3';
    const pwReq = (document.getElementById("pwreq").checked) ? '1' : '0';
    const protectSensitive = (document.getElementById("protectSensitive").checked) ? '1' : '0';

    const motionTriggers = getMotionTriggers();
    let occupancyDuration = Math.max(parseInt(document.getElementById("occupancyDuration").value), 0);
    if (isNaN(occupancyDuration)) occupancyDuration = 0;
    occupancyDuration = ((occupancyDuration <= 10) ? occupancyDuration : (occupancyDuration <= 32) ? ((occupancyDuration - 10) * 5) + 10 : 0) * 60; // convert mins to secs

    const LEDidle = (document.getElementById("LEDidle2").checked) ? 2
        : (document.getElementById("LEDidle1").checked) ? 1 : 0;
    let rebootHours = Math.max(Math.min(parseInt(document.getElementById("rebootHours").value), 72), 0);
    if (isNaN(rebootHours)) rebootHours = 0;
    let newDeviceName = document.getElementById("newDeviceName").value.substring(0, 30).trim();
    if (newDeviceName.length == 0) newDeviceName = serverStatus.deviceName;
    const wifiPhyMode = (document.getElementById("wifiPhyMode3").checked) ? '3'
        : (document.getElementById("wifiPhyMode2").checked) ? '2'
            : (document.getElementById("wifiPhyMode1").checked) ? '1'
                : '0';
    const wifiPower = Math.max(Math.min(parseInt(document.getElementById("wifiPower").value), 20), 0);
    let vehicleThreshold = Math.max(Math.min(parseInt(document.getElementById("vehicleThreshold").value), 300), 5);
    if (isNaN(vehicleThreshold)) vehicleThreshold = 0;
    const vehicleHomeKit = (document.getElementById("vehicleHomeKit").checked) ? '1' : '0';
    const vehicleOccupancyHomeKit = (document.getElementById("vehicleOccupancyHomeKit").checked) ? '1' : '0';
    const vehicleArrivingHomeKit = (document.getElementById("vehicleArrivingHomeKit").checked) ? '1' : '0';
    const vehicleDepartingHomeKit = (document.getElementById("vehicleDepartingHomeKit").checked) ? '1' : '0';
    const laserEnabled = (document.getElementById("laserEnabled").checked) ? '1' : '0';
    const laserHomeKit = (document.getElementById("laserHomeKit").checked) ? '1' : '0';
    const laserOnDoorOpen = (document.getElementById("laserOnDoorOpen").checked) ? '1' : '0';
    const dcOpenClose = (document.getElementById("dcOpenClose").checked) ? '1' : '0';
    const dcBypassTTC = (document.getElementById("dcBypassTTC").checked) ? '1' : '0';
    const useToggle = (document.getElementById("useToggle").checked) ? '1' : '0';
    const obstFromStatus = (document.getElementById("obstFromStatus").checked) ? '1' : '0';
    const reverseOnStop = (document.getElementById("reverseOnStop").checked) ? '1' : '0';
    // Encoder settings — only present in dry contact mode on ESP32 firmware
    const encoderEnabled = (document.getElementById("encoderEnabled").checked) ? '1' : '0';
    const encoderReversed = (document.getElementById("encoderReversed").checked) ? '1' : '0';
    const wpDisconnectOnTx = (document.getElementById("wpDisconnectOnTx").checked) ? '1' : '0';

    let assistDuration = Math.max(Math.min(parseInt(document.getElementById("assistDuration").value), 300), 0);
    if (isNaN(assistDuration)) assistDuration = 0;

    let dcDebounceDuration = Math.max(Math.min(parseInt(document.getElementById("dcDebounceDuration").value), 1000), 50);
    if (isNaN(dcDebounceDuration)) dcDebounceDuration = 50;

    const syslogEn = (document.getElementById("syslogEn").checked) ? '1' : '0';
    let syslogIP = document.getElementById("syslogIP").value.substring(0, 15);
    if (syslogIP.length == 0) syslogIP = serverStatus.syslogIP;
    let syslogPort = document.getElementById("syslogPort").value.substring(0, 5);
    if (syslogPort.length == 0 || Number(syslogPort) == 0) syslogPort = serverStatus.syslogPort;
    const syslogList = document.getElementById("syslogFacility");
    const syslogFacility = Number(syslogList.options[syslogList.selectedIndex].value);
    const logLevel = (document.getElementById("logLevel5").checked) ? 5
        : (document.getElementById("logLevel4").checked) ? 4
            : (document.getElementById("logLevel3").checked) ? 3
                : (document.getElementById("logLevel2").checked) ? 2
                    : (document.getElementById("logLevel1").checked) ? 1 : 0;

    const staticIP = (document.getElementById("staticIP").checked) ? '1' : '0';
    let localIP = document.getElementById("IPaddress").value.substring(0, 15);
    if (localIP.length == 0) localIP = serverStatus.localIP;
    let subnetMask = document.getElementById("IPnetmask").value.substring(0, 15);
    if (subnetMask.length == 0) subnetMask = serverStatus.subnetMask;
    let gatewayIP = document.getElementById("IPgateway").value.substring(0, 15);
    if (gatewayIP.length == 0) gatewayIP = serverStatus.gatewayIP;
    let nameserverIP = document.getElementById("IPnameserver").value.substring(0, 15);
    if (nameserverIP.length == 0) nameserverIP = serverStatus.nameserverIP;
    const enableNTP = (document.getElementById("enableNTP").checked) ? '1' : '0';
    let ntpServer = document.getElementById("ntpServer").value.substring(0, 63).trim();
    if (ntpServer.length == 0) ntpServer = serverStatus.ntpServer;
    const enableIPv6 = (document.getElementById("enableIPv6").checked) ? '1' : '0';
    const list = document.getElementById("timeZoneInput");
    const timeZone = list.options[list.selectedIndex].text + ';' + list.options[list.selectedIndex].value;
    const homespanCLI = (document.getElementById("homespanCLI").checked) ? '1' : '0';
    const lightHomeKit = (document.getElementById("lightHomeKit").checked) ? '1' : '0';
    const motionHomeKit = (document.getElementById("motionHomeKit").checked) ? '1' : '0';
    const stopDoorHomeKit = (document.getElementById("stopDoorHomeKit").checked) ? '1' : '0';

    // check IP addresses valid
    const regexIPv4 = /^(([0-9]|[1-9][0-9]|1[0-9]{2}|2[0-4][0-9]|25[0-5])\.){3}([0-9]|[1-9][0-9]|1[0-9]{2}|2[0-4][0-9]|25[0-5])$/i;

    if (!(regexIPv4.test(localIP) && regexIPv4.test(subnetMask) && regexIPv4.test(gatewayIP) && regexIPv4.test(nameserverIP) && regexIPv4.test(syslogIP))) {
        console.error(`Invalid IP address(s): ${localIP} / ${subnetMask} / ${gatewayIP} / ${nameserverIP} / ${syslogIP}`);
        alert(`Invalid IP address(s): ${localIP} / ${subnetMask} / ${gatewayIP} / ${nameserverIP} / ${syslogIP}`);
        return;
    }

    const reboot = await setGDO("GDOSecurityType", gdoSec,
        "passwordRequired", pwReq,
        "protectSensitive", protectSensitive,
        "rebootSeconds", (rebootHours * 60 * 60),
        "deviceName", newDeviceName,
        "wifiPhyMode", wifiPhyMode,
        "wifiPower", wifiPower,
        "TTCseconds", TTCseconds,
        "builtInTTC", builtInTTC,
        "TTClight", TTClight,
        "TTCsound", TTCsound,
        "vehicleThreshold", vehicleThreshold,
        "vehicleHomeKit", vehicleHomeKit,
        "vehicleOccupancyHomeKit", vehicleOccupancyHomeKit,
        "vehicleArrivingHomeKit", vehicleArrivingHomeKit,
        "vehicleDepartingHomeKit", vehicleDepartingHomeKit,
        "laserEnabled", laserEnabled,
        "laserHomeKit", laserHomeKit,
        "laserOnDoorOpen", laserOnDoorOpen,
        "dcOpenClose", dcOpenClose,
        "dcBypassTTC", dcBypassTTC,
        "useToggle", useToggle,
        "assistDuration", assistDuration,
        "motionTriggers", motionTriggers,
        "occupancyDuration", occupancyDuration,
        "LEDidle", LEDidle,
        "staticIP", staticIP,
        "localIP", localIP,
        "subnetMask", subnetMask,
        "gatewayIP", gatewayIP,
        "nameserverIP", nameserverIP,
        "enableNTP", enableNTP,
        "ntpServer", ntpServer,
        "enableIPv6", enableIPv6,
        "timeZone", timeZone,
        "syslogEn", syslogEn,
        "syslogIP", syslogIP,
        "syslogPort", syslogPort,
        "syslogFacility", syslogFacility,
        "logLevel", logLevel,
        "obstFromStatus", obstFromStatus,
        "reverseOnStop", reverseOnStop,
        "dcDebounceDuration", dcDebounceDuration,
        "homespanCLI", homespanCLI,
        "lightHomeKit", lightHomeKit,
        "motionHomeKit", motionHomeKit,
        "stopDoorHomeKit", stopDoorHomeKit,
        "encoderEnabled", encoderEnabled,
        "encoderReversed", encoderReversed,
        "wpDisconnectOnTx", wpDisconnectOnTx,
    );
    if (reboot) {
        countdown(rebootSeconds, "Settings saved, RATGDO device rebooting...&nbsp;");
    }
    else {
        // No need to reboot, but return to main page to reload status.
        location.href = "/";
    }
    return;
}

async function resetDoor() {
    if (confirm('Reset door open/close history, rolling codes and presence of motion sensor. Settings will not change but device will reboot, are you sure?')) {
        await setGDO("resetDoor", true);
        countdown(rebootSeconds, "Door reset, RATGDO device rebooting...&nbsp;");
    }
    return;
}

async function resetEncoderCal() {
    if (confirm('Clear encoder calibration data? The encoder will re-learn open/close positions on the next full open and close cycle.')) {
        await setGDO("resetEncoderCal", '1');
        document.getElementById("encSteps").innerHTML = '0';
    }
    return;
}

async function setSSID() {
    if (confirm('This will scan for available WiFi networks from where you can '
        + 'select a network SSID.\n\nAre you sure?')) {
        location.href = "/wifiap.html";
    }
    return;
}

async function bootSoftAP() {
    if (confirm('This will reboot RATGDO device into Soft Access Point mode from where you can '
        + 'select a WiFi network SSID.\n\nYou must connect your laptop or mobile device to '
        + 'WiFi Network: "' + document.getElementById("deviceName").innerHTML.replace(/\s/g, '-') + '" and then connect your browser to IP address: '
        + '192.168.4.1\n\nAre you sure?')) {
        await setGDO("softAPmode", true);
        countdown(rebootSeconds, "RATGDO device rebooting...&nbsp;");
    }
    return;
}

async function factoryReset() {
    if (confirm('-- WARNING -- WARNING --\n\nThis will erase ALL settings and factory reset your device.  It will delete the HomeKit accessory. '
        + 'You must delete the accessory from Apple Home and re-pair the device.\n\nYou will LOSE ALL AUTOMATIONS associated with this device\n\nAre you sure?')) {
        if (confirm('ARE YOU REALLY SURE?')) {
            await setGDO("factoryReset", true);
            countdown(rebootSeconds, "RATGDO device rebooting...&nbsp;");
        }
    }
    return;
}

// Functions to support mobile device swipe-down to reload...
let pStart = { x: 0, y: 0 };
let pStop = { x: 0, y: 0 };
function swipeStart(e) {
    if (typeof e['targetTouches'] !== "undefined") {
        const touch = e.targetTouches[0];
        pStart.x = touch.screenX;
        pStart.y = touch.screenY;
    } else {
        pStart.x = e.screenX;
        pStart.y = e.screenY;
    }
}
function swipeEnd(e) {
    if (typeof e['changedTouches'] !== "undefined") {
        const touch = e.changedTouches[0];
        pStop.x = touch.screenX;
        pStop.y = touch.screenY;
    } else {
        pStop.x = e.screenX;
        pStop.y = e.screenY;
    }
    swipeCheck();
}
function swipeCheck() {
    const changeY = pStart.y - pStop.y;
    const changeX = pStart.x - pStop.x;
    if (isPullDown(changeY, changeX)) {
        // alert('Swipe Down!');
        location.reload();
    }
}
function isPullDown(dY, dX) {
    // methods of checking slope, length, direction of line created by swipe action
    return dY < 0 && (
        (Math.abs(dX) <= 100 && Math.abs(dY) >= 300)
        || (Math.abs(dX) / Math.abs(dY) <= 0.3 && dY >= 60)
    );
}

// Generate a UUID.  Cannot use crypto.randomUUID() because that will only run
// in a secure environment, which is not possible with ratgdo.
function uuidv4() {
    return "10000000-1000-4000-8000-100000000000".replace(/[018]/g, c =>
        (+c ^ crypto.getRandomValues(new Uint8Array(1))[0] & 15 >> +c / 4).toString(16)
    );
}

// MD5 Hash function from
// https://stackoverflow.com/questions/14733374/how-to-generate-an-md5-hash-from-a-string-in-javascript-node-js
// We use this to obfuscate a new password/credentials when sent to server so that
// it is not obvious in the network transmission
//
// Note... this function has been changed from the original to work on an ArrayBuffer typed to Uint8Array.
// Strings must be encoded into such an array before calling this function.
var MD5 = function (d) { var r = M(V(Y(X(d), 8 * d.length))); return r.toLowerCase(); }; function M(d) { for (var _, m = "0123456789ABCDEF", f = "", r = 0; r < d.length; r++)_ = d[r], f += m.charAt(_ >>> 4 & 15) + m.charAt(15 & _); return f; } function X(d) { for (var _ = Array(d.length >> 2), m = 0; m < _.length; m++)_[m] = 0; for (m = 0; m < 8 * d.length; m += 8)_[m >> 5] |= (255 & d[m / 8]) << m % 32; return _; } function V(d) { for (var _ = Array(), m = 0; m < 32 * d.length; m += 8)_.push(d[m >> 5] >>> m % 32 & 255); return _; } function Y(d, _) { d[_ >> 5] |= 128 << _ % 32, d[14 + (_ + 64 >>> 9 << 4)] = _; for (var m = 1732584193, f = -271733879, r = -1732584194, i = 271733878, n = 0; n < d.length; n += 16) { var h = m, t = f, g = r, e = i; f = md5_ii(f = md5_ii(f = md5_ii(f = md5_ii(f = md5_hh(f = md5_hh(f = md5_hh(f = md5_hh(f = md5_gg(f = md5_gg(f = md5_gg(f = md5_gg(f = md5_ff(f = md5_ff(f = md5_ff(f = md5_ff(f, r = md5_ff(r, i = md5_ff(i, m = md5_ff(m, f, r, i, d[n + 0], 7, -680876936), f, r, d[n + 1], 12, -389564586), m, f, d[n + 2], 17, 606105819), i, m, d[n + 3], 22, -1044525330), r = md5_ff(r, i = md5_ff(i, m = md5_ff(m, f, r, i, d[n + 4], 7, -176418897), f, r, d[n + 5], 12, 1200080426), m, f, d[n + 6], 17, -1473231341), i, m, d[n + 7], 22, -45705983), r = md5_ff(r, i = md5_ff(i, m = md5_ff(m, f, r, i, d[n + 8], 7, 1770035416), f, r, d[n + 9], 12, -1958414417), m, f, d[n + 10], 17, -42063), i, m, d[n + 11], 22, -1990404162), r = md5_ff(r, i = md5_ff(i, m = md5_ff(m, f, r, i, d[n + 12], 7, 1804603682), f, r, d[n + 13], 12, -40341101), m, f, d[n + 14], 17, -1502002290), i, m, d[n + 15], 22, 1236535329), r = md5_gg(r, i = md5_gg(i, m = md5_gg(m, f, r, i, d[n + 1], 5, -165796510), f, r, d[n + 6], 9, -1069501632), m, f, d[n + 11], 14, 643717713), i, m, d[n + 0], 20, -373897302), r = md5_gg(r, i = md5_gg(i, m = md5_gg(m, f, r, i, d[n + 5], 5, -701558691), f, r, d[n + 10], 9, 38016083), m, f, d[n + 15], 14, -660478335), i, m, d[n + 4], 20, -405537848), r = md5_gg(r, i = md5_gg(i, m = md5_gg(m, f, r, i, d[n + 9], 5, 568446438), f, r, d[n + 14], 9, -1019803690), m, f, d[n + 3], 14, -187363961), i, m, d[n + 8], 20, 1163531501), r = md5_gg(r, i = md5_gg(i, m = md5_gg(m, f, r, i, d[n + 13], 5, -1444681467), f, r, d[n + 2], 9, -51403784), m, f, d[n + 7], 14, 1735328473), i, m, d[n + 12], 20, -1926607734), r = md5_hh(r, i = md5_hh(i, m = md5_hh(m, f, r, i, d[n + 5], 4, -378558), f, r, d[n + 8], 11, -2022574463), m, f, d[n + 11], 16, 1839030562), i, m, d[n + 14], 23, -35309556), r = md5_hh(r, i = md5_hh(i, m = md5_hh(m, f, r, i, d[n + 1], 4, -1530992060), f, r, d[n + 4], 11, 1272893353), m, f, d[n + 7], 16, -155497632), i, m, d[n + 10], 23, -1094730640), r = md5_hh(r, i = md5_hh(i, m = md5_hh(m, f, r, i, d[n + 13], 4, 681279174), f, r, d[n + 0], 11, -358537222), m, f, d[n + 3], 16, -722521979), i, m, d[n + 6], 23, 76029189), r = md5_hh(r, i = md5_hh(i, m = md5_hh(m, f, r, i, d[n + 9], 4, -640364487), f, r, d[n + 12], 11, -421815835), m, f, d[n + 15], 16, 530742520), i, m, d[n + 2], 23, -995338651), r = md5_ii(r, i = md5_ii(i, m = md5_ii(m, f, r, i, d[n + 0], 6, -198630844), f, r, d[n + 7], 10, 1126891415), m, f, d[n + 14], 15, -1416354905), i, m, d[n + 5], 21, -57434055), r = md5_ii(r, i = md5_ii(i, m = md5_ii(m, f, r, i, d[n + 12], 6, 1700485571), f, r, d[n + 3], 10, -1894986606), m, f, d[n + 10], 15, -1051523), i, m, d[n + 1], 21, -2054922799), r = md5_ii(r, i = md5_ii(i, m = md5_ii(m, f, r, i, d[n + 8], 6, 1873313359), f, r, d[n + 15], 10, -30611744), m, f, d[n + 6], 15, -1560198380), i, m, d[n + 13], 21, 1309151649), r = md5_ii(r, i = md5_ii(i, m = md5_ii(m, f, r, i, d[n + 4], 6, -145523070), f, r, d[n + 11], 10, -1120210379), m, f, d[n + 2], 15, 718787259), i, m, d[n + 9], 21, -343485551), m = safe_add(m, h), f = safe_add(f, t), r = safe_add(r, g), i = safe_add(i, e); } return Array(m, f, r, i); } function md5_cmn(d, _, m, f, r, i) { return safe_add(bit_rol(safe_add(safe_add(_, d), safe_add(f, i)), r), m); } function md5_ff(d, _, m, f, r, i, n) { return md5_cmn(_ & m | ~_ & f, d, _, r, i, n); } function md5_gg(d, _, m, f, r, i, n) { return md5_cmn(_ & f | m & ~f, d, _, r, i, n); } function md5_hh(d, _, m, f, r, i, n) { return md5_cmn(_ ^ m ^ f, d, _, r, i, n); } function md5_ii(d, _, m, f, r, i, n) { return md5_cmn(m ^ (_ | ~f), d, _, r, i, n); } function safe_add(d, _) { var m = (65535 & d) + (65535 & _); return (d >> 16) + (_ >> 16) + (m >> 16) << 16 | 65535 & m; } function bit_rol(d, _) { return d << _ | d >>> 32 - _; }
