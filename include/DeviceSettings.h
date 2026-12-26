#pragma once
#include <Arduino.h>
#include <WebServer.h>
// Settings affecting networking/authentication are immutable until reboot.
void deviceSettings_begin();
const char* deviceSettings_hostname();
const char* deviceSettings_user();
const char* deviceSettings_password();
bool deviceSettings_saveIdentity(const String& name,const String& user,const String& password);
void deviceSettings_tick(bool connected);
void deviceSettings_registerRoutes(WebServer& server);
