#include "DeviceSettings.h"
#include "StreamAuth.h"
#include "StreamServer.h"
#include "NetworkManager.h"
#include "StickDisplay.h"
#include "AudioPipeline.h"
#include <Preferences.h>
#include <ESPmDNS.h>
#include <Update.h>
#include <WiFi.h>

static String host,user,password;
static bool mdns=false;
static bool priorConnected=false;
static uint32_t wifiLosses=0;
static IPAddress boundIp;
static bool uploadStarted=false, uploadOk=false, uploadPaused=false;
static size_t uploadExpected=0;
static uint32_t uploadActivity=0;
static void finishUpload();

static bool nameValid(const String& n) {
    if(!n.length()||n.length()>32||n[0]=='-'||n[n.length()-1]=='-')return false;
    for(size_t i=0;i<n.length();++i){char c=n[i];if(!((c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='-'))return false;}
    return true;
}
static bool authValueValid(const String& v,size_t min,size_t max,bool username) {
    if(v.length()<min||v.length()>max)return false;
    for(size_t i=0;i<v.length();++i){char c=v[i];
        if(c<'!'||c>'~')return false;
        if(username&&!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='-'||c=='_'||c=='.'))return false;
    }
    return true;
}
void deviceSettings_begin(){
    host="ipmic-"+String((uint32_t)(ESP.getEfuseMac()&0xffffff),HEX);
    user=STREAM_AUTH_USER;password=STREAM_AUTH_PASSWORD;
    Preferences p;if(p.begin("mic_device",true)){
        String r=p.getString("identity","");
        int a=r.indexOf('\n'),b=r.indexOf('\n',a+1);
        if(a>0&&b>a){
            String n=r.substring(0,a),u=r.substring(a+1,b),pw=r.substring(b+1);
            if(nameValid(n)&&authValueValid(u,1,32,true)&&(pw.isEmpty()||authValueValid(pw,12,64,false))){host=n;user=u;password=pw;}
        }
        p.end();
    }
}
const char* deviceSettings_hostname(){return host.c_str();}
const char* deviceSettings_user(){return user.c_str();}
const char* deviceSettings_password(){return password.c_str();}
bool deviceSettings_saveIdentity(const String& name,const String& newUser,const String& newPassword){
    if(!nameValid(name)||!authValueValid(newUser,1,32,true)||(!newPassword.isEmpty()&&!authValueValid(newPassword,12,64,false)))return false;
    // One NVS blob per identity so a power cut cannot persist a partial credential pair.
    Preferences p;if(!p.begin("mic_device",false))return false;
    String record=name+"\n"+newUser+"\n"+newPassword;
    bool ok=p.putString("identity",record)>0;
    p.end();return ok;
}
void deviceSettings_tick(bool connected){
    if(uploadPaused&&millis()-uploadActivity>5000){
        if(uploadStarted&&!uploadOk)Update.abort();
        uploadOk=false;finishUpload();
    }
    if(priorConnected&&!connected)++wifiLosses;
    priorConnected=connected;
    if(mdns&&(!connected||boundIp!=WiFi.localIP())){MDNS.end();mdns=false;}

    if(connected&&!mdns){
        static uint32_t last=0;
        if(last&&millis()-last<10000)return;last=millis();
        mdns=MDNS.begin(host.c_str());
        if(mdns){boundIp=WiFi.localIP();MDNS.addService("http","tcp",80);MDNS.addService("rtsp","tcp",8554);}
    }
}
static bool csrf(WebServer& s){return s.header("X-ESP32MIC-CSRF")=="1";}
static void error(WebServer& s,int code,const char* msg){s.send(code,"application/json",String("{\"error\":\"")+msg+"\"}");}
static void finishUpload(){
    if(uploadPaused){streamServer_resume();uploadPaused=false;}
    uploadStarted=false;
}
void deviceSettings_registerRoutes(WebServer& s){
    s.on("/api/device",HTTP_GET,[&s](){
        if(!streamAuthWeb(s))return;
        auto b=stickDisplay_status();auto a=audioPipeline_getMetrics();
        s.send(200,"application/json",String("{\"hostname\":\"")+host+"\",\"username\":\""+(authValueValid(user,1,32,true)?user:String(""))+"\",\"mdns\":"+(mdns?"true":"false")+",\"auth_enabled\":"+(streamAuthEnabled()?"true":"false")+",\"wifi_losses\":"+wifiLosses+",\"battery_mv\":"+b.batteryMv+",\"charging\":"+(b.charging?"true":"false")+",\"usb_power\":"+(b.usbPower?"true":"false")+",\"rms_level\":"+a.rms_level+",\"produced_samples\":"+a.produced_samples+",\"last_audio_age_ms\":"+uint32_t(millis()-a.last_produced_ms)+",\"display_timeout_s\":"+b.timeoutSeconds+",\"display_brightness\":"+b.brightness+"}");
    });
    s.on("/api/action/identity",HTTP_POST,[&s](){
        if(!streamAuthWeb(s))return;
        if(!csrf(s)){error(s,403,"CSRF");return;}
        if(!networkManager_staConnected()){error(s,409,"Connect to Wi-Fi first");return;}
        String pw=s.arg("password");if(!pw.length())pw=password;
        if(!deviceSettings_saveIdentity(s.arg("hostname"),s.arg("username"),pw)){error(s,400,"Invalid settings or NVS write failed");return;}
        s.send(200,"application/json","{\"ok\":true,\"reboot_required\":true}");
    });
    s.on("/api/action/display",HTTP_POST,[&s](){
        if(!streamAuthWeb(s))return;
        if(!csrf(s)){error(s,403,"CSRF");return;}
        if(!s.hasArg("brightness")||!s.hasArg("timeout")||!stickDisplay_configure(s.arg("brightness").toInt(),s.arg("timeout").toInt())){error(s,400,"Invalid or unsupported display setting");return;}
        s.send(200,"application/json","{\"ok\":true}");
    });
    s.on("/api/action/ota",HTTP_POST,[&s](){
        if(!streamAuthWeb(s)){if(uploadStarted)Update.abort();finishUpload();return;}
        if(!csrf(s)||!streamAuthEnabled()){if(uploadStarted)Update.abort();finishUpload();error(s,403,"OTA requires authentication");return;}
        if(!uploadOk){finishUpload();error(s,400,"Firmware upload failed");return;}
        uploadOk=false;
        s.send(200,"application/json","{\"ok\":true,\"rebooting\":true}");delay(300);ESP.restart();
    },[&s](){
        HTTPUpload& f=s.upload();uploadActivity=millis();
        if(f.status==UPLOAD_FILE_START){
            if(uploadStarted) { Update.abort();finishUpload(); }
            uploadOk=false;uploadStarted=false;
            if(!streamAuthEnabled()||!s.authenticate(deviceSettings_user(),deviceSettings_password())||!csrf(s)||!networkManager_staConnected())return;
            uploadPaused=true;
            if(!streamServer_requestStopAndWait(2500)){finishUpload();return;}
            String size=s.header("X-Firmware-Size");
            char* end=nullptr;unsigned long bytes=strtoul(size.c_str(),&end,10);
            if(!size.length()||!end||*end||bytes<1024||bytes>ESP.getFreeSketchSpace()){finishUpload();return;}
            uploadExpected=bytes;
            uploadStarted=Update.begin(uploadExpected,U_FLASH);
            if(!uploadStarted)finishUpload();
        }else if(f.status==UPLOAD_FILE_WRITE && uploadStarted){
            if(Update.write(f.buf,f.currentSize)!=f.currentSize){Update.abort();finishUpload();}
        }else if(f.status==UPLOAD_FILE_END && uploadStarted){
            uploadOk=f.totalSize==uploadExpected && Update.end(false) && Update.isFinished();
            if(!uploadOk){Update.abort();finishUpload();}
        }else if(f.status==UPLOAD_FILE_ABORTED){
            if(uploadStarted)Update.abort();uploadOk=false;finishUpload();
        }
    });
}
