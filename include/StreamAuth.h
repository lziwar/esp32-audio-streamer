#pragma once
#include <Arduino.h>
#include <WebServer.h>
#include "DeviceSettings.h"
#include "mbedtls/base64.h"
#include "esp_system.h"

#ifndef STREAM_AUTH_USER
#define STREAM_AUTH_USER "admin"
#endif
#ifndef STREAM_AUTH_PASSWORD
#define STREAM_AUTH_PASSWORD ""
#endif

inline bool streamAuthEnabled() { return strlen(deviceSettings_password())>0; }
inline bool streamAuthWeb(WebServer& s) {
    if (!streamAuthEnabled() || s.authenticate(deviceSettings_user(), deviceSettings_password())) return true;
    s.requestAuthentication(BASIC_AUTH, "ESP32 microphone"); return false;
}
inline String streamAuthBase64(const uint8_t* v, size_t n) {
    unsigned char buf[192]; size_t len=0;
    if(mbedtls_base64_encode(buf,sizeof(buf),&len,v,n)!=0) return String();
    return String((const char*)buf);
}
inline bool streamAuthHeader(const String& received) {
    if(!streamAuthEnabled()) return true;
    String creds=String(deviceSettings_user())+":"+deviceSettings_password();
    String expected="Basic "+streamAuthBase64((const uint8_t*)creds.c_str(),creds.length());
    return received==expected;
}
// A short-lived browser capability is boot-scoped, available only from the
// authenticated management API. Local HTTP/RTSP/WS remain plaintext.
inline const char* streamAuthWsToken() {
    static char token[33]={};
    static portMUX_TYPE mux=portMUX_INITIALIZER_UNLOCKED;
    portENTER_CRITICAL(&mux);
    if(!token[0]) {
        uint32_t r[4]={esp_random(),esp_random(),esp_random(),esp_random()};
        snprintf(token,sizeof(token),"%08lx%08lx%08lx%08lx",(unsigned long)r[0],(unsigned long)r[1],(unsigned long)r[2],(unsigned long)r[3]);
    }
    portEXIT_CRITICAL(&mux);
    return token;
}
