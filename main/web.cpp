#include "web.h"
#include "config.h"
#include "mqtt.h"
#include "ota_http.h"
#include "fault_log.h"
#include "supervisor.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "wifi-captiveportal.h"
#include "portal_style.h"
#include "cJSON.h"
#include "esp_log.h"
#include <sstream>
#include <string.h>
#include "esp_app_desc.h"

extern "C" const char *TAG;
#define MULTILINE_STRING(...) #__VA_ARGS__

static bool startsWith(const char *search, const char *match) {
    return strncmp(search, match, strlen(match)) == 0;
}

static uint8_t hexValue(const char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return 0;
}

static void unencode(char *buf, const char *src, int size) {
    while (*src && size > 1) {
        if (*src == '%') {
            auto msn = hexValue(src[1]);
            auto lsn = hexValue(src[2]);
            src += 3;
            *buf++ = (char)(msn * 16 + lsn);
            size--;
        } else {
            *buf++ = *src++;
            size--;
        }
    }
    *buf = 0;
}

static const char *wifiReason(uint8_t reason) {
    switch (reason) {
        case WIFI_REASON_AUTH_EXPIRE: return "authentication expired";
        case WIFI_REASON_AUTH_LEAVE: return "deauthenticated by AP";
        case WIFI_REASON_DISASSOC_DUE_TO_INACTIVITY: return "inactivity";
        case WIFI_REASON_ASSOC_TOOMANY: return "AP is full";
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT: return "4-way handshake timeout";
        case WIFI_REASON_BEACON_TIMEOUT: return "lost AP signal";
        case WIFI_REASON_NO_AP_FOUND: return "AP not found";
        case WIFI_REASON_AUTH_FAIL: return "authentication failed";
        case WIFI_REASON_ASSOC_FAIL: return "association failed";
        case WIFI_REASON_HANDSHAKE_TIMEOUT: return "handshake timeout";
        case WIFI_REASON_CONNECTION_FAIL: return "connection failed";
        default: return nullptr;
    }
}

static std::string wifiError(const wifi_error_t &e) {
    const char *reason = wifiReason(e.reason);
    std::string s = reason ? std::string(reason) + ", " : "";
    s += "reason " + std::to_string(e.reason);
    if (e.rssi != -128) s += ", " + std::to_string(e.rssi) + " dBm";
    return s;
}

static const char *resetReason(uint8_t reason) {
    switch (reason) {
        case ESP_RST_PANIC: return "crash";
        case ESP_RST_INT_WDT: return "interrupt watchdog";
        case ESP_RST_TASK_WDT: return "task watchdog";
        case ESP_RST_WDT: return "watchdog";
        case ESP_RST_BROWNOUT: return "low supply voltage";
        case ESP_RST_PWR_GLITCH: return "supply glitch";
        case ESP_RST_CPU_LOCKUP: return "CPU lockup";
        default: return "unknown";
    }
}

static std::string duration(int64_t s) {
    if (s < 0) s = 0;
    char buf[32];
    if (s < 60) snprintf(buf, sizeof(buf), "%ds", (int)s);
    else if (s < 3600) snprintf(buf, sizeof(buf), "%dm %ds", (int)(s / 60), (int)(s % 60));
    else if (s < 86400) snprintf(buf, sizeof(buf), "%dh %dm", (int)(s / 3600), (int)(s % 3600 / 60));
    else snprintf(buf, sizeof(buf), "%dd %dh", (int)(s / 86400), (int)(s % 86400 / 3600));
    return buf;
}

static void faultLogHtml(std::stringstream &html) {
    static fault_entry_t faults[FAULT_LOG_SIZE]; // Static to save stack: there's only one HTTP task
    int n = fault_log_read(faults, FAULT_LOG_SIZE);
    int64_t now = fault_log_now_s();

    html << "<section><h2>Status</h2>\n"
         << (supervisor_is_fault()
             ? "<p class='status bad'>Not connected to MQTT: the boiler is paused until the connection is restored"
             : "<p class='status ok'>Connected to MQTT")
         << "</p>\n<h3>Recent faults</h3>\n";

    if (n == 0) {
        html << "None\n";
    } else {
        // We don't know the time of day, so the browser works it out from the age
        html << "<table class='stack'>\n<tr><th>Time</th><th>Fault</th><th>Duration</th><th>Recovery attempts</th></tr>\n";
        for (int i = 0; i < n; i++) {
            const fault_entry_t &f = faults[i];
            int64_t age = now > f.start_s ? now - f.start_s : 0;
            html << "<tr><td class='age' data-age='" << std::to_string(age) << "'>" << duration(age) << " ago</td><td>";
            switch (f.kind) {
                case FAULT_NO_WIFI: html << "No WiFi connection"; break;
                case FAULT_NO_IP: html << "WiFi connected, but no IP address"; break;
                case FAULT_MQTT_DISCONNECTED: html << "Unable to connect to MQTT"; break;
                case FAULT_MQTT_NO_REPLY: html << "MQTT connected, but not answering"; break;
                case FAULT_RESET: html << "Unexpected restart: " << resetReason(f.reset_reason); break;
                default: html << "Unknown"; break;
            }
            if (f.wifi_first.rssi) html << "<br>First WiFi error: " << wifiError(f.wifi_first);
            if (f.wifi_last.rssi && f.wifi_last.reason != f.wifi_first.reason) html << "<br>Then: " << wifiError(f.wifi_last);
            html << "</td><td data-label='Duration'>";
            if (f.kind != FAULT_RESET) html << (f.end_s ? duration(f.end_s - f.start_s) : "Ongoing");
            html << "</td><td data-label='Recovery'>";
            if (f.radio_restarts) html << "WiFi restarted x" << std::to_string(f.radio_restarts) << " ";
            if (f.power_downs) html << "Powered down x" << std::to_string(f.power_downs);
            html << "</td></tr>\n";
        }
        html << "</table>\n";
    }
    html << "<p class='note'>History since mains power was applied, " << duration(now) << " ago</p></section>\n"
         << "<script>document.querySelectorAll('.age').forEach(function(e) {"
            " e.title = e.textContent;"
            " e.textContent = new Date(Date.now() - e.dataset.age * 1000).toLocaleString(); });</script>\n";
}

class Ch4ConfigPortal : public HttpGetHandler {
public:
    esp_err_t getHandler(httpd_req_t *req) override {
        const esp_app_desc_t *app_desc = esp_app_get_description();
        char versionDetail[110] = {0};
        snprintf((char *)versionDetail, sizeof versionDetail, "%s %s %s",
               app_desc->version, app_desc->date, app_desc->time);

        static char buffer[1024];

        if (startsWith(req->uri, "/process")) {
            const char *json = strchr(req->uri, '?');
            if (json) {
                unencode(buffer, json + 1, sizeof(buffer));

                // Parse the JSON. If it has connectivity fields, update NVS directly.
                cJSON *root = cJSON_Parse(buffer);
                if (root) {
                    ch4_config_t cfg;
                    config_load(&cfg);
                    bool net_changed = false;

                    cJSON *ssid = cJSON_GetObjectItem(root, "ssid");
                    if (ssid && cJSON_IsString(ssid)) {
                        strncpy(cfg.ssid, ssid->valuestring, sizeof(cfg.ssid) - 1);
                        net_changed = true;
                    }
                    cJSON *pwd = cJSON_GetObjectItem(root, "pwd");
                    if (pwd && cJSON_IsString(pwd)) {
                        strncpy(cfg.wifi_pwd, pwd->valuestring, sizeof(cfg.wifi_pwd) - 1);
                        net_changed = true;
                    }
                    cJSON *mqtt = cJSON_GetObjectItem(root, "mqtt");
                    if (mqtt && cJSON_IsString(mqtt)) {
                        strncpy(cfg.mqtt_url, mqtt->valuestring, sizeof(cfg.mqtt_url) - 1);
                        net_changed = true;
                    }
                    cJSON *dev = cJSON_GetObjectItem(root, "device_name");
                    if (dev && cJSON_IsString(dev)) {
                        strncpy(cfg.device_name, dev->valuestring, sizeof(cfg.device_name) - 1);
                        net_changed = true;
                    }

                    if (net_changed) {
                        config_save(&cfg);
                    }

                    cJSON_Delete(root);

                    // Pass the same buffer to the shared MQTT processor to handle mode/pause/ota
                    process_state_json(buffer);
                }
            }
        } else if (startsWith(req->uri, "/close")) {
            esp_restart();
        } else if (is_captive_portal_active() && strcmp(req->uri, "/") != 0) {
            httpd_resp_set_status(req, "302 Found");
            httpd_resp_set_hdr(req, "Location", get_portal_redirect_url());
            const char *resp_str = "<html><body>Redirecting</body></html>";
            httpd_resp_send(req, resp_str, HTTPD_RESP_USE_STRLEN);
            return ESP_OK;
        }

        httpd_resp_set_type(req, "text/html");

        ch4_config_t current_cfg;
        config_load(&current_cfg);

        std::stringstream html;
        html << "<!DOCTYPE html>\n"
            "<html>\n"
            "<head>\n"
            "<meta charset=\"UTF-8\">\n"
            "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n"
            "<title>FreeHouse CH-4 Config</title>\n"
            << PORTAL_STYLE <<
            "<script>\n"
            MULTILINE_STRING(
                function processMessage(e, k, v) {
                    if (e instanceof HTMLElement) {
                        if (k === undefined) k = e.name || e.id;
                        if (v === undefined) {
                            v = (e.type === 'checkbox') ? e.checked : e.value;
                        }
                    }
                    fetch("/process?" + JSON.stringify({[k]: v}));
                }

                function sendConfig() {
                    let ssid = document.getElementById('ssid').value;
                    let pwd = document.getElementById('pwd').value;
                    let mqtt = document.getElementById('mqtt').value;
                    let device_name = document.getElementById('device_name').value;
                    fetch("/process?" + JSON.stringify({"ssid": ssid, "pwd": pwd, "mqtt": mqtt, "device_name": device_name}));
                }

                function trigger_ota(btn) {
                    btn.disabled = true;
                    btn.innerText = 'Triggering...';
                    fetch("/process?" + JSON.stringify({"ota": true})).then((res) => {
                        if (!res.ok) throw new Error("HTTP " + res.status);
                        btn.innerText = 'Updating Device...';
                    }).catch((e) => {
                        btn.disabled = false;
                        btn.innerText = 'Failed. Retry?';
                    });
                }

                function showScanOverlay(nets) {
                    var existing = document.getElementById('scan_overlay');
                    if (existing) existing.remove();
                    var overlay = document.createElement('div');
                    overlay.id = 'scan_overlay';
                    overlay.style.cssText = 'position:fixed;top:0;left:0;right:0;bottom:0;background:rgba(0,0,0,0.5);display:flex;align-items:center;justify-content:center;z-index:100';
                    var box = document.createElement('div');
                    box.style.cssText = 'background:#fff;padding:1em;border-radius:8px;max-width:320px;width:90%;max-height:80vh;overflow-y:auto';
                    var title = document.createElement('h3');
                    title.textContent = 'Select Network';
                    title.style.margin = '0 0 0.5em';
                    box.appendChild(title);
                    if (nets.length === 0) {
                        var p = document.createElement('p');
                        p.textContent = 'No networks found';
                        box.appendChild(p);
                    }
                    nets.forEach(function(net) {
                        var row = document.createElement('div');
                        row.style.cssText = 'padding:0.5em;cursor:pointer;border-bottom:1px solid #eee;display:flex;justify-content:space-between;align-items:center';
                        var name = document.createElement('span');
                        name.textContent = net.ssid;
                        var rssi = document.createElement('span');
                        rssi.style.cssText = 'color:#888;font-size:0.85em;margin-left:1em;white-space:nowrap';
                        rssi.textContent = net.rssi + ' dBm';
                        row.appendChild(name);
                        row.appendChild(rssi);
                        row.onclick = function() {
                            document.getElementById('ssid').value = net.ssid;
                            overlay.remove();
                        };
                        box.appendChild(row);
                    });
                    var closeBtn = document.createElement('button');
                    closeBtn.textContent = 'Cancel';
                    closeBtn.style.cssText = 'display:block;margin-top:0.5em';
                    closeBtn.onclick = function() { overlay.remove(); };
                    box.appendChild(closeBtn);
                    overlay.appendChild(box);
                    overlay.onclick = function(e) { if (e.target === overlay) overlay.remove(); };
                    document.body.appendChild(overlay);
                }

                function scanWifi() {
                    var btn = document.getElementById('scan_btn');
                    btn.disabled = true;
                    btn.textContent = 'Scanning...';
                    function done() { btn.disabled = false; btn.textContent = 'Scan'; }
                    fetch('/scan').then(function(res) { return res.json(); }).then(function(nets) {
                        done();
                        showScanOverlay(nets);
                    }).catch(function() {
                        done();
                        alert('Scan failed');
                    });
                }
            )
            "\n</script>\n"
            "</head>\n"
            "<body>\n"
            "<h1>FreeHouse CH-4 Relay</h1>\n";

        faultLogHtml(html);

        html <<
            "<section><h2>Relay Control</h2>\n"
            "<label><input name='mode' onclick='processMessage(this, \"mode\", \"on\")' type='radio' " << (strcmp(current_cfg.mode, "on") == 0 ? "checked" : "") << ">On</label>\n"
            "<label><input name='mode' onclick='processMessage(this, \"mode\", \"clock\")' type='radio' " << (strcmp(current_cfg.mode, "clock") == 0 ? "checked" : "") << ">Clock</label>\n"
            "<label><input name='mode' onclick='processMessage(this, \"mode\", \"off\")' type='radio' " << (strcmp(current_cfg.mode, "off") == 0 ? "checked" : "") << ">Off</label>\n"
            "<hr style='border:0;border-top:1px solid var(--line)'>\n"
            "<label><input name='pause' onchange='processMessage(this, \"pause\", this.checked)' type='checkbox' " << (current_cfg.pause ? "checked" : "") << ">Pause</label></section>\n"

            "<section class='net'><h2>Networking Config</h2>\n"
            "<div class='row'><label>WiFi SSID<input id='ssid' value=\"" << current_cfg.ssid << "\"></label><button id='scan_btn' onclick='scanWifi()'>Scan</button></div>\n"
            "<label>WiFi Password<input id='pwd' value=\"" << current_cfg.wifi_pwd << "\"></label>\n"
            "<label>MQTT URL<input id='mqtt' value=\"" << current_cfg.mqtt_url << "\"></label>\n"
            "<label>Device Name<input id='device_name' value=\"" << current_cfg.device_name << "\"></label>\n"
            "<button onclick='sendConfig()'>Save Network Config</button></section>\n"

            "<section><h2>Actions</h2>\n"
            "<button onclick='window.location.href = \"/close\"'>Restart / Apply WiFi</button>\n"
            "<button id='ota_btn' onclick='trigger_ota(this)'>Trigger HTTP OTA Update</button>\n"
            "<p class='note'>Version " << versionDetail << "</p></section>\n"
            "</body></html>";

        httpd_resp_send(req, html.str().c_str(), HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }
};

static Ch4ConfigPortal portal;

void web_config_start(void) {
    // Only starts the HTTP server parts (not the soft-AP). Soft-AP can use this too.
    start_web_server(&portal);
}

void captive_portal_start(const char *sta_ssid) {
    start_captive_portal(&portal, "FreeHouse-CH4", sta_ssid);
}
