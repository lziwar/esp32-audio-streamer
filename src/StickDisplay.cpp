#include "StickDisplay.h"
#if defined(M5STICKC_PLUS_PDM) && M5STICKC_PLUS_PDM
#include <Arduino.h>
#include <WiFi.h>
#include <Wire.h>
#include <SPI.h>
#include <Preferences.h>
#include "AudioPipeline.h"
#include "StreamServer.h"

// Original StickC Plus ST7789, 135x240 portrait, physical panel offset.
static SPIClass lcd(VSPI);
static bool ready=false;
static StickStatus status={-1,false,false,0,3};
static uint32_t lastActivity=0;
static bool screenOn=true;
static uint8_t backlightLevel(int level){return level==1?0x90:level==2?0xa0:0xc0;}
static bool pmuRead(uint8_t reg,uint8_t* out,uint8_t count){
    Wire1.beginTransmission(0x34);Wire1.write(reg);
    if(Wire1.endTransmission(false)!=0||Wire1.requestFrom(uint8_t(0x34),count)!=count)return false;
    for(int i=0;i<count;++i)out[i]=Wire1.read();return true;
}
StickStatus stickDisplay_status(){return status;}
static constexpr int CS=5, DC=23, RST=18, W=135, H=240;
static bool pmuWrite(uint8_t reg,uint8_t mask,uint8_t value) {
    Wire1.beginTransmission(0x34); Wire1.write(reg);
    if(Wire1.endTransmission(false)!=0 || Wire1.requestFrom(uint8_t(0x34),uint8_t(1))!=1) return false;
    uint8_t v=(Wire1.read()&~mask)|(value&mask);
    Wire1.beginTransmission(0x34);Wire1.write(reg);Wire1.write(v);return Wire1.endTransmission()==0;
}
static void cmd(uint8_t c,const uint8_t* v=nullptr,size_t n=0) {
    digitalWrite(DC,LOW);lcd.transfer(c);digitalWrite(DC,HIGH);
    while(n--)lcd.transfer(*v++);
}
static void beginTx(){lcd.beginTransaction(SPISettings(20000000,MSBFIRST,SPI_MODE0));digitalWrite(CS,LOW);}
static void endTx(){digitalWrite(CS,HIGH);lcd.endTransaction();}
static void window(int x,int y,int w,int h) {
    uint16_t a=x+52,b=y+40,c=a+w-1,d=b+h-1;
    uint8_t xdata[]={uint8_t(a>>8),uint8_t(a),uint8_t(c>>8),uint8_t(c)};
    uint8_t ydata[]={uint8_t(b>>8),uint8_t(b),uint8_t(d>>8),uint8_t(d)};
    cmd(0x2a,xdata,4);cmd(0x2b,ydata,4);cmd(0x2c);
}
static void fill(int x,int y,int w,int h,uint16_t color) {
    if(w<=0||h<=0||x<0||y<0||x+w>W||y+h>H)return;
    beginTx();window(x,y,w,h);for(int i=0;i<w*h;++i)lcd.transfer16(color);endTx();
}
// Compact 5x7 column glyphs, enough for IP address and status text.
static const uint8_t letters[36][5]={
 {0x3e,0x51,0x49,0x45,0x3e},{0,0x42,0x7f,0x40,0},{0x42,0x61,0x51,0x49,0x46},{0x21,0x41,0x45,0x4b,0x31},{0x18,0x14,0x12,0x7f,0x10},{0x27,0x45,0x45,0x45,0x39},{0x3c,0x4a,0x49,0x49,0x30},{1,0x71,9,5,3},{0x36,0x49,0x49,0x49,0x36},{6,0x49,0x49,0x29,0x1e},
 {0x7e,0x11,0x11,0x11,0x7e},{0x7f,0x49,0x49,0x49,0x36},{0x3e,0x41,0x41,0x41,0x22},{0x7f,0x41,0x41,0x22,0x1c},{0x7f,0x49,0x49,0x49,0x41},{0x7f,9,9,9,1},{0x3e,0x41,0x49,0x49,0x7a},{0x7f,8,8,8,0x7f},{0,0x41,0x7f,0x41,0},{0x20,0x40,0x41,0x3f,1},{0x7f,8,0x14,0x22,0x41},{0x7f,0x40,0x40,0x40,0x40},{0x7f,2,0x0c,2,0x7f},{0x7f,4,8,0x10,0x7f},{0x3e,0x41,0x41,0x41,0x3e},{0x7f,9,9,9,6},{0x3e,0x41,0x51,0x21,0x5e},{0x7f,9,0x19,0x29,0x46},{0x46,0x49,0x49,0x49,0x31},{1,1,0x7f,1,1},{0x3f,0x40,0x40,0x40,0x3f},{0x1f,0x20,0x40,0x20,0x1f},{0x3f,0x40,0x38,0x40,0x3f},{0x63,0x14,8,0x14,0x63},{7,8,0x70,8,7},{0x61,0x51,0x49,0x45,0x43}
};
static uint8_t glyph(char c,int i) {
    if(i==5)return 0;
    if(c>='0'&&c<='9')return letters[c-'0'][i];
    if(c>='A'&&c<='Z')return letters[c-'A'+10][i];
    if(c=='.'&&i==2)return 0x60;if(c=='-')return 8;return 0;
}
static void text(int x,int y,const char* s,int scale,uint16_t color) {
    while(*s&&x+6*scale<=W) {
        beginTx();window(x,y,6*scale,8*scale);
        for(int row=0;row<8*scale;++row)for(int col=0;col<6*scale;++col)
            lcd.transfer16((glyph(*s,col/scale)&(1<<(row/scale)))?color:0);
        endTx();++s;x+=6*scale;
    }
}
static void screenPower(bool on){
    if(screenOn==on)return;
    beginTx();cmd(on?0x29:0x28);endTx();
    pmuWrite(0x12,0x04,on?0x04:0);
    screenOn=on;
}
bool stickDisplay_configure(int brightness,int timeout){
    if(!ready||brightness<1||brightness>3||(timeout!=0&&timeout!=30&&timeout!=60&&timeout!=300))return false;
    Preferences p;if(!p.begin("mic_display",false))return false;
    uint16_t packed=uint16_t(timeout*4+brightness);
    bool ok=p.putUShort("config",packed)==sizeof(packed);p.end();if(!ok)return false;
    status.brightness=brightness;status.timeoutSeconds=timeout;lastActivity=millis();
    pmuWrite(0x28,0xf0,backlightLevel(brightness));screenPower(true);return true;
}
void stickDisplay_begin() {
    // Set only the display rails (LDO2/3) using vendor voltage settings.
    Wire1.begin(21,22,100000);
    if(!pmuWrite(0x28,0xff,0xcc)||!pmuWrite(0x12,0x0c,0x0c))return;
    pmuWrite(0x82,0x80,0x80); // Enable battery voltage ADC only.
    pinMode(CS,OUTPUT);pinMode(DC,OUTPUT);pinMode(RST,OUTPUT);digitalWrite(CS,HIGH);
    lcd.begin(13,-1,15,CS);
    digitalWrite(RST,LOW);delay(20);digitalWrite(RST,HIGH);delay(120);
    beginTx();cmd(0x01);endTx();delay(150);
    beginTx();cmd(0x11);endTx();delay(120);
    const uint8_t fmt=0x55,mad=0;
    beginTx();cmd(0x3a,&fmt,1);cmd(0x36,&mad,1);cmd(0x21);cmd(0x13);cmd(0x29);endTx();
    ready=true;
    Preferences p;if(p.begin("mic_display",true)){
        uint16_t packed=p.getUShort("config",3);p.end();
        int t=packed/4,b=packed%4;
        if(b>=1&&b<=3&&(t==0||t==30||t==60||t==300)){status.brightness=b;status.timeoutSeconds=t;}
    }
    pmuWrite(0x28,0xf0,backlightLevel(status.brightness));
    pinMode(37,INPUT);pinMode(39,INPUT);lastActivity=millis();
    fill(0,0,W,H,0);text(5,12,"IP MIC",3,0x07ff);
}
void stickDisplay_tick(){
    if(!ready)return;
    if(!digitalRead(37)||!digitalRead(39)){lastActivity=millis();screenPower(true);}
    static uint32_t last=0;if(millis()-last<1000)return;last=millis();
    uint8_t v[2],p[2];
    if(pmuRead(0x78,v,2))status.batteryMv=(((int)v[0]<<4)|(v[1]&15))*11/10;
    else status.batteryMv=-1;
    if(pmuRead(0x00,p,2)){status.usbPower=p[0]&0x20;status.charging=p[1]&0x40;}
    if(status.timeoutSeconds&&millis()-lastActivity>uint32_t(status.timeoutSeconds)*1000){screenPower(false);return;}
    if(!screenOn)return;
    char line[24];bool connected=WiFi.status()==WL_CONNECTED;
    fill(0,50,W,20,0);text(5,53,connected?"WIFI OK":"SETUP AP",2,connected?0x07e0:0xffe0);
    String ip=connected?WiFi.localIP().toString():WiFi.softAPIP().toString();
    fill(0,80,W,10,0);text(5,81,ip.c_str(),1,0xffff);
    fill(0,103,W,18,0);snprintf(line,sizeof(line),"%ld DBM",connected?(long)WiFi.RSSI():0L);text(5,104,line,2,0xffff);
    fill(0,131,W,18,0);text(5,132,g_stream_active?"LIVE":"IDLE",2,g_stream_active?0xf800:0x07e0);
    text(5,162,"MIC LEVEL",2,0xffff);
    auto m=audioPipeline_getMetrics();int bar=(int)m.peak_level*125/32767;
    fill(5,188,125,12,0x4208);fill(5,188,bar,12,0x07e0);
    if(status.batteryMv>0){snprintf(line,sizeof(line),"%d MV %s",status.batteryMv,status.charging?"CHG":"");fill(0,212,W,12,0);text(5,213,line,1,0xffff);}
}
#else
void stickDisplay_begin(){}
void stickDisplay_tick(){}
StickStatus stickDisplay_status(){return {-1,false,false,0,0};}
bool stickDisplay_configure(int,int){return false;}
#endif
