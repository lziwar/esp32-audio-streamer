#pragma once
struct StickStatus { int batteryMv; bool charging,usbPower; int timeoutSeconds,brightness; };
void stickDisplay_begin();
void stickDisplay_tick();
StickStatus stickDisplay_status();
bool stickDisplay_configure(int brightness,int timeoutSeconds);
