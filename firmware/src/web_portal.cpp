#include "web_portal.h"
#include "config.h"
#include "battery.h"

#include <WiFi.h>
#include <WebServer.h>
#include <LittleFS.h>
#include <esp_wifi.h>

static WebServer s_server(HTTP_PORT);
static File      s_uploadFile;
static uint8_t*  s_p_active_slot     = nullptr;
static bool      s_routes_registered = false;
static bool      s_portal_active     = false;

static bool     s_exit_requested  = false;
static uint32_t s_exit_request_ms = 0;
static bool        s_upload_ok       = false;
static uint8_t     s_upload_slot     = 1;
static bool        s_upload_is_bin   = false;
static size_t      s_last_log_bytes  = 0;
static const char* s_upload_err      = "upload_failed";

static const char* TMP_UPLOAD_PATH   = "/upload.tmp";

// ============================================================================
// ROUTE HANDLERS
// ============================================================================

static void send_cors_json(int code, const char* json) {
    s_server.sendHeader("Access-Control-Allow-Origin", "*");
    s_server.sendHeader("Connection", "close");
    s_server.send(code, "application/json", json);
}

static void handle_root() {
    if (LittleFS.exists("/index.html")) {
        File f = LittleFS.open("/index.html", "r");
        if (f && !f.isDirectory()) {
            s_server.streamFile(f, "text/html");
            f.close();
            return;
        }
    }

    if (LittleFS.exists("/index.html.gz")) {
        File f = LittleFS.open("/index.html.gz", "r");
        if (f && !f.isDirectory()) {
            s_server.sendHeader("Content-Encoding", "gzip");
            s_server.streamFile(f, "text/html");
            f.close();
            return;
        }
    }

    s_server.send(200, "text/html", "<h1>ESP32 ALIVE BUT NO HTML FILE</h1>");
}

static void handle_api_status() {
    uint16_t mv        = battery_get_mv();
    uint8_t  pct       = battery_get_percentage();
    bool     chg       = battery_is_charging();
    size_t   total     = LittleFS.totalBytes();
    size_t   used      = LittleFS.usedBytes();
    size_t   freeBytes = (total > used) ? (total - used) : 0;
    uint8_t  slot      = s_p_active_slot ? *s_p_active_slot : 1;

    char json[160];
    snprintf(json, sizeof(json),
        "{\"vbat_mv\":%u,\"percent\":%u,\"slot\":%u,\"free_bytes\":%u,\"total_bytes\":%u,\"charging\":%s}",
        mv, pct, slot, (unsigned int)freeBytes, (unsigned int)total, chg ? "true" : "false"
    );

    send_cors_json(200, json);
}

static void handle_api_select() {
    if (s_server.hasArg("slot") && s_p_active_slot) {
        uint8_t target = (uint8_t)s_server.arg("slot").toInt();
        if (target >= 1 && target <= TOTAL_SLOTS) {
            *s_p_active_slot = target;
            send_cors_json(200, "{\"status\":\"ok\"}");
            return;
        }
    }
    send_cors_json(400, "{\"error\":\"invalid_slot\"}");
}

static void handle_api_delete() {
    if (s_server.hasArg("slot")) {
        uint8_t s = (uint8_t)s_server.arg("slot").toInt();
        if (s >= 1 && s <= MEDIA_SLOTS) {
            char pathGif[16];
            char pathBin[16];
            snprintf(pathGif, sizeof(pathGif), "/slot%u.gif", s);
            snprintf(pathBin, sizeof(pathBin), "/slot%u.bin", s);

            bool removed = false;
            if (LittleFS.exists(pathGif)) {
                LittleFS.remove(pathGif);
                removed = true;
            }
            if (LittleFS.exists(pathBin)) {
                LittleFS.remove(pathBin);
                removed = true;
            }

            if (removed) {
                send_cors_json(200, "{\"status\":\"deleted\"}");
                return;
            }
        }
    }
    send_cors_json(404, "{\"error\":\"not_found\"}");
}

static size_t get_file_size_if_exists(const char* path) {
    if (!LittleFS.exists(path)) return 0;
    File f = LittleFS.open(path, "r");
    if (!f) return 0;
    size_t sz = f.size();
    f.close();
    return sz;
}

static void handle_file_upload() {
    HTTPUpload& upload = s_server.upload();

    if (upload.status == UPLOAD_FILE_START) {
        s_upload_ok      = false;
        s_upload_err     = "upload_failed";
        s_last_log_bytes = 0;

        if (s_uploadFile) s_uploadFile.close();
        if (LittleFS.exists(TMP_UPLOAD_PATH)) LittleFS.remove(TMP_UPLOAD_PATH);

        uint8_t targetSlot = 1;
        if (s_server.hasArg("slot")) {
            targetSlot = (uint8_t)s_server.arg("slot").toInt();
        }

        if (targetSlot < 1 || targetSlot > MEDIA_SLOTS) {
            s_upload_err = "invalid_slot";
            Serial.println(F("[WEB] Upload rejected: invalid slot"));
            return;
        }

        String lowerName = upload.filename;
        lowerName.toLowerCase();
        if (!lowerName.endsWith(".gif") && !lowerName.endsWith(".bin")) {
            s_upload_err = "unsupported_format";
            Serial.println(F("[WEB] Upload rejected: unsupported format"));
            return;
        }

        s_upload_slot   = targetSlot;
        s_upload_is_bin = lowerName.endsWith(".bin");

        size_t totalFs = LittleFS.totalBytes();
        size_t usedFs  = LittleFS.usedBytes();
        size_t freeFs  = (totalFs > usedFs) ? (totalFs - usedFs) : 0;

        char oldGif[16], oldBin[16];
        snprintf(oldGif, sizeof(oldGif), "/slot%u.gif", s_upload_slot);
        snprintf(oldBin, sizeof(oldBin), "/slot%u.bin", s_upload_slot);
        size_t oldSlotBytes = get_file_size_if_exists(oldGif) + get_file_size_if_exists(oldBin);

        // Оцениваем ожидаемый размер файла по Content-Length запроса
        size_t contentLen = 0;
        if (s_server.hasHeader("Content-Length")) {
            contentLen = (size_t)s_server.header("Content-Length").toInt();
        }

        Serial.printf("[WEB] Upload start -> slot %u (%s), req=%u KB, free=%u KB / total=%u KB\n",
                      s_upload_slot,
                      s_upload_is_bin ? "BIN" : "GIF",
                      (unsigned int)(contentLen / 1024),
                      (unsigned int)(freeFs / 1024),
                      (unsigned int)(totalFs / 1024));

        // Если файл заведомо больше даже с учётом очистки текущего слота — отказываем сразу
        if (contentLen > 0 && (freeFs + oldSlotBytes) < (contentLen + 4096)) {
            s_upload_err = "storage_full";
            Serial.printf("[WEB] Upload rejected immediately: need %u KB, max available %u KB\n",
                          (unsigned int)(contentLen / 1024),
                          (unsigned int)((freeFs + oldSlotBytes) / 1024));
            return;
        }

        // Если места хватает только за счёт перезаписи текущего слота — освобождаем слот заранее
        if (contentLen > 0 && freeFs < (contentLen + 8192) && oldSlotBytes > 0) {
            Serial.println(F("[WEB] Freeing current slot file to fit large upload..."));
            if (LittleFS.exists(oldGif)) LittleFS.remove(oldGif);
            if (LittleFS.exists(oldBin)) LittleFS.remove(oldBin);
        }

        s_uploadFile = LittleFS.open(TMP_UPLOAD_PATH, "w");
        if (!s_uploadFile) {
            s_upload_err = "fs_open_failed";
            Serial.println(F("[WEB] Upload error: failed to open /upload.tmp"));
            return;
        }

        s_upload_ok = true;
    }
    else if (upload.status == UPLOAD_FILE_WRITE) {
        if (!s_upload_ok || !s_uploadFile) {
            yield();
            return;
        }

        size_t totalFs = LittleFS.totalBytes();
        size_t usedFs  = LittleFS.usedBytes();
        size_t freeFs  = (totalFs > usedFs) ? (totalFs - usedFs) : 0;

        if (freeFs < upload.currentSize + 4096) {
            Serial.printf("[WEB] Upload stopped: LittleFS full at %u KB!\n",
                          (unsigned int)(upload.totalSize / 1024));
            s_upload_ok  = false;
            s_upload_err = "storage_full";
            s_uploadFile.close();
            LittleFS.remove(TMP_UPLOAD_PATH);
            return;
        }

        size_t written = s_uploadFile.write(upload.buf, upload.currentSize);
        if (written != upload.currentSize) {
            Serial.println(F("[WEB] Upload error: flash write failed!"));
            s_upload_ok  = false;
            s_upload_err = "write_error";
            s_uploadFile.close();
            LittleFS.remove(TMP_UPLOAD_PATH);
            return;
        }

        if (upload.totalSize - s_last_log_bytes >= 262144) { // каждые 256 КБ
            s_last_log_bytes = upload.totalSize;
            Serial.printf("[WEB] Uploading... %u KB\n", (unsigned int)(upload.totalSize / 1024));
        }

        yield();
    }
    else if (upload.status == UPLOAD_FILE_END) {
        if (s_uploadFile) {
            s_uploadFile.flush();
            s_uploadFile.close();
        }

        if (!s_upload_ok || upload.totalSize == 0) {
            if (upload.totalSize == 0) s_upload_err = "empty_file";
            s_upload_ok = false;
            if (LittleFS.exists(TMP_UPLOAD_PATH)) LittleFS.remove(TMP_UPLOAD_PATH);
            Serial.printf("[WEB] Upload finished with error: %s\n", s_upload_err);
            return;
        }

        if (s_upload_is_bin && upload.totalSize != (240UL * 240UL * 2UL)) {
            s_upload_ok  = false;
            s_upload_err = "invalid_bin_size";
            LittleFS.remove(TMP_UPLOAD_PATH);
            Serial.println(F("[WEB] Upload error: invalid .bin size (must be 115200 bytes)"));
            return;
        }

        char finalPath[16];
        char altPath[16];
        snprintf(finalPath, sizeof(finalPath), s_upload_is_bin ? "/slot%u.bin" : "/slot%u.gif", s_upload_slot);
        snprintf(altPath,   sizeof(altPath),   s_upload_is_bin ? "/slot%u.gif" : "/slot%u.bin", s_upload_slot);

        if (LittleFS.exists(altPath))   LittleFS.remove(altPath);
        if (LittleFS.exists(finalPath)) LittleFS.remove(finalPath);

        if (!LittleFS.rename(TMP_UPLOAD_PATH, finalPath)) {
            s_upload_ok  = false;
            s_upload_err = "rename_failed";
            LittleFS.remove(TMP_UPLOAD_PATH);
            Serial.println(F("[WEB] Upload error: rename failed"));
            return;
        }

        Serial.printf("[WEB] Upload complete: %s (%u KB)\n",
                      finalPath, (unsigned int)(upload.totalSize / 1024));
    }
    else if (upload.status == UPLOAD_FILE_ABORTED) {
        if (s_uploadFile) s_uploadFile.close();
        s_upload_ok  = false;
        s_upload_err = "aborted";
        if (LittleFS.exists(TMP_UPLOAD_PATH)) LittleFS.remove(TMP_UPLOAD_PATH);
        Serial.println(F("[WEB] Upload aborted by client."));
    }
}

static String get_content_type(const String& path) {
    if (path.endsWith(".html"))      return "text/html";
    else if (path.endsWith(".css"))  return "text/css";
    else if (path.endsWith(".js"))   return "application/javascript";
    else if (path.endsWith(".json")) return "application/json";
    else if (path.endsWith(".png"))  return "image/png";
    else if (path.endsWith(".gif"))  return "image/gif";
    else if (path.endsWith(".jpg") || path.endsWith(".jpeg")) return "image/jpeg";
    else if (path.endsWith(".ico"))  return "image/x-icon";
    else if (path.endsWith(".svg"))  return "image/svg+xml";
    else if (path.endsWith(".bin"))  return "application/octet-stream";
    return "text/plain";
}

static void handle_not_found() {
    String uri = s_server.uri();

    if (LittleFS.exists(uri)) {
        File f = LittleFS.open(uri, "r");
        if (f && !f.isDirectory()) {
            s_server.streamFile(f, get_content_type(uri));
            f.close();
            return;
        }
        if (f) f.close();
    }

    if (LittleFS.exists(uri + ".gz")) {
        File f = LittleFS.open(uri + ".gz", "r");
        if (f && !f.isDirectory()) {
            s_server.sendHeader("Content-Encoding", "gzip");
            s_server.streamFile(f, get_content_type(uri));
            f.close();
            return;
        }
        if (f) f.close();
    }

    if (uri.indexOf("generate_204") >= 0 || uri.indexOf("gen_204") >= 0) {
        s_server.send(204, "text/plain", "");
        return;
    }

    if (uri.indexOf("hotspot") >= 0 || uri.indexOf("canonical") >= 0) {
        s_server.send(200, "text/html", "<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>");
        return;
    }

    if (uri.indexOf("connecttest") >= 0 || uri.indexOf("ncsi") >= 0) {
        s_server.send(200, "text/plain", "Microsoft Connect Test");
        return;
    }

    s_server.send(404, "text/plain", "Not Found");
}

// ============================================================================
// LIFECYCLE ROUTINES
// ============================================================================

void web_portal_start(uint8_t *p_active_slot) {
    s_p_active_slot = p_active_slot;
    if (s_portal_active) return;

    setCpuFrequencyMhz(160);
    delay(30);

    WiFi.persistent(false);
    WiFi.disconnect(true);
    WiFi.mode(WIFI_AP);
    esp_wifi_start();

    // Ограничиваем мощность ДО запуска SoftAP (защита от просадки питания / brownout)
    WiFi.setTxPower(WIFI_POWER_8_5dBm);
    // Отключаем энергосбережение модема — загрузка файлов ускоряется в 5-10 раз
    esp_wifi_set_ps(WIFI_PS_NONE);

    IPAddress apIP;
    apIP.fromString(AP_IP_STR);
    WiFi.softAPConfig(apIP, apIP, IPAddress(255, 255, 255, 0));
    bool ap_ok = WiFi.softAP(AP_SSID, AP_PASS, 1, 0, 4);
    WiFi.setTxPower(WIFI_POWER_8_5dBm);
    delay(80);

    if (!s_routes_registered) {
        const char* headerKeys[] = { "Content-Length" };
        s_server.collectHeaders(headerKeys, 1);

        s_server.on("/", HTTP_GET, handle_root);

        s_server.on("/generate_204", HTTP_GET, []() { s_server.send(204, "text/plain", ""); });
        s_server.on("/gen_204", HTTP_GET, []() { s_server.send(204, "text/plain", ""); });
        s_server.on("/hotspot-detect.html", HTTP_GET, []() {
            s_server.send(200, "text/html", "<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>");
        });
        s_server.on("/canonical.html", HTTP_GET, []() {
            s_server.send(200, "text/html", "<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>");
        });

        s_server.on("/api/status", HTTP_GET, handle_api_status);
        s_server.on("/api/select", HTTP_POST, handle_api_select);
        s_server.on("/api/delete", HTTP_POST, handle_api_delete);
        s_server.on("/api/exit", HTTP_POST, []() {
        send_cors_json(200, "{\"status\":\"ok\"}");
        s_exit_requested  = true;
        s_exit_request_ms = millis();
        });

        s_server.on("/api/upload", HTTP_POST, []() {
            if (s_upload_ok) {
                send_cors_json(200, "{\"status\":\"success\"}");
            } else {
                char errJson[96];
                snprintf(errJson, sizeof(errJson), "{\"status\":\"error\",\"error\":\"%s\"}", s_upload_err);
                int code = (strcmp(s_upload_err, "storage_full") == 0) ? 507 : 400;
                send_cors_json(code, errJson);
            }
        }, handle_file_upload);

        s_server.onNotFound(handle_not_found);
        s_routes_registered = true;
    }

    s_server.begin();
    s_portal_active = true;

    Serial.printf("[WEB] Portal live: Status=%s, SSID=%s, IP=%s\n",
                  ap_ok ? "OK" : "FAIL",
                  AP_SSID,
                  WiFi.softAPIP().toString().c_str());
}

void web_portal_stop(void) {
    if (!s_portal_active) return;

    if (s_uploadFile) s_uploadFile.close();
    if (LittleFS.exists(TMP_UPLOAD_PATH)) LittleFS.remove(TMP_UPLOAD_PATH);

    s_server.stop();
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_OFF);

    setCpuFrequencyMhz(80);
    s_portal_active = false;
    Serial.println(F("[WEB] Portal shut down. Wi-Fi powered OFF."));
}

void web_portal_update(void) {
    if (!s_portal_active) return;
    s_server.handleClient();
}
bool web_portal_should_exit(void) {
    if (s_exit_requested && (millis() - s_exit_request_ms >= 150)) {
        s_exit_requested = false;
        return true;
    }
    return false;
}

bool web_portal_has_clients(void) {
    if (!s_portal_active) return false;
    return (WiFi.softAPgetStationNum() > 0);
}