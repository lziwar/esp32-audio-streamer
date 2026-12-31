// StreamServer.cpp — Dedicated HTTP + RTSP/TCP server for live audio streaming.
// HTTP task runs on STREAM_PORT (default 81).
// RTSP task runs on RTSP_PORT (default 8554) and serves RTP/AVP/TCP L16 mono.
// Both share the same PCM ring buffer and single-client gate (g_stream_active).

#include "StreamServer.h"
#include "AppState.h"
#include "AudioPipeline.h"

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include "StreamAuth.h"
#include "mbedtls/sha1.h"
#include <lwip/sockets.h>
#include <errno.h>
#include <new>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/ringbuf.h"

// RTSP_PORT default is defined in StreamServer.h via #define, but we need it
// here before that include pulls it in.  Guard against redefinition.
#ifndef RTSP_PORT
#define RTSP_PORT 8554
#endif

// ------------------------------------------------------------
// Logging (mirrors main.cpp convention)
// ------------------------------------------------------------
#ifndef LOG_LEVEL
#define LOG_LEVEL 2
#endif

#if LOG_LEVEL >= 3
#define LOGD(fmt, ...) Serial.printf("[D][SS] " fmt, ##__VA_ARGS__)
#else
#define LOGD(...) do {} while (0)
#endif

#if LOG_LEVEL >= 2
#define LOGI(fmt, ...) Serial.printf("[I][SS] " fmt, ##__VA_ARGS__)
#define LOGW(fmt, ...) Serial.printf("[W][SS] " fmt, ##__VA_ARGS__)
#else
#define LOGI(...) do {} while (0)
#define LOGW(...) do {} while (0)
#endif

#if LOG_LEVEL >= 1
#define LOGE(fmt, ...) Serial.printf("[E][SS] " fmt, ##__VA_ARGS__)
#else
#define LOGE(...) do {} while (0)
#endif

// ------------------------------------------------------------
// Compile-time configuration
// ------------------------------------------------------------
#ifndef STREAM_PORT
#define STREAM_PORT 81
#endif
#ifndef STREAM_WAV_ENABLE
#define STREAM_WAV_ENABLE 0
#endif
#ifndef SAMPLE_RATE_HZ
#define SAMPLE_RATE_HZ 48000
#endif

// FreeRTOS task configuration (HTTP stream task)
#ifndef STREAM_TASK_STACK_WORDS
#define STREAM_TASK_STACK_WORDS 8192
#endif
#ifndef STREAM_TASK_PRIORITY
#define STREAM_TASK_PRIORITY 5
#endif
// Pin stream task to core 0 so it doesn't starve the Arduino loop on core 1.
#ifndef STREAM_TASK_CORE
#define STREAM_TASK_CORE 0
#endif

// FreeRTOS task configuration (RTSP task)
#ifndef RTSP_TASK_STACK_WORDS
#define RTSP_TASK_STACK_WORDS 8192
#endif
#ifndef RTSP_TASK_PRIORITY
#define RTSP_TASK_PRIORITY 5
#endif
#ifndef RTSP_TASK_CORE
#define RTSP_TASK_CORE 0
#endif

// RTSP hardening: consecutive ring-buf receive timeouts (each 1 s) before
// treating the RTSP streaming session as dead.
#ifndef RTSP_IDLE_TIMEOUT_COUNT
#define RTSP_IDLE_TIMEOUT_COUNT 30
#endif

// Max consecutive write-failure retries inside the RTSP RTP send loop.
#ifndef RTSP_WRITE_STALL_LIMIT
#define RTSP_WRITE_STALL_LIMIT 500
#endif

// Inactivity timeout (ms) before we close a connected-but-not-playing RTSP
// client (i.e. stuck after SETUP, never sent PLAY).
#ifndef RTSP_SETUP_TIMEOUT_MS
#define RTSP_SETUP_TIMEOUT_MS 30000
#endif

// ------------------------------------------------------------
// Hardening tunables
// Consecutive zero-byte writes before we give up on a stalled client.
// Raised from 200 to 500 to tolerate short TCP back-pressure bursts that occur
// when BirdNET-Go is busy processing a segment.
#ifndef STREAM_WRITE_STALL_LIMIT
#define STREAM_WRITE_STALL_LIMIT 500
#endif
// Max consecutive ring-buffer receive timeouts (each 1 s) before treating
// the session as idle/dead and exiting.  Raised from 5 to 30 so a 30-second
// gap (e.g. pipeline restart or heavy processing pause) does not drop the
// stream client prematurely.
#ifndef STREAM_IDLE_TIMEOUT_COUNT
#define STREAM_IDLE_TIMEOUT_COUNT 30
#endif

// ------------------------------------------------------------
// Module state
// ------------------------------------------------------------
volatile bool            g_stream_active           = false;
volatile StreamTransport g_stream_active_transport = STREAM_TRANSPORT_NONE;
volatile uint32_t        g_stream_connect_count    = 0;
volatile uint32_t        g_http_connect_count      = 0;
volatile uint32_t        g_stream_tx_bytes         = 0;
volatile uint32_t        g_stream_write_stalls     = 0;
volatile uint32_t        g_stream_timeout_count    = 0;
volatile bool            g_stream_stop_requested   = false;

// RTSP-specific state
volatile uint32_t g_rtsp_connect_count = 0;
volatile bool     g_rtsp_streaming     = false;

// Combined last-session diagnostics
volatile StreamDisconnectReason g_stream_last_disconnect_reason   = STREAM_DISC_NONE;
volatile uint32_t               g_stream_session_started_ms       = 0;
volatile uint32_t               g_stream_last_session_duration_ms = 0;
volatile uint32_t               g_stream_last_session_tx_bytes    = 0;
volatile StreamTransport        g_stream_last_transport           = STREAM_TRANSPORT_NONE;

// RTSP per-transport last-session diagnostics
volatile StreamDisconnectReason g_rtsp_last_disconnect_reason   = STREAM_DISC_NONE;
volatile uint32_t               g_rtsp_last_session_duration_ms = 0;
volatile uint32_t               g_rtsp_last_session_tx_bytes    = 0;

static WiFiServer s_stream_server(STREAM_PORT);
static volatile bool s_httpReady=false, s_rtspReady=false;
static TaskHandle_t s_stream_task = nullptr;

// RTSP server (raw TCP, port 8554)
static WiFiServer   s_rtsp_server(RTSP_PORT);
static TaskHandle_t s_rtsp_task = nullptr;

// ------------------------------------------------------------
// Disconnect reason name helper
// ------------------------------------------------------------
const char* streamServer_transportName(StreamTransport t) {
    switch (t) {
        case STREAM_TRANSPORT_NONE: return "none";
        case STREAM_TRANSPORT_HTTP: return "http";
        case STREAM_TRANSPORT_RTSP: return "rtsp";
        case STREAM_TRANSPORT_WS: return "websocket";
        case STREAM_TRANSPORT_MULTIPLE: return "multiple";
        default:                    return "unknown";
    }
}

const char* streamServer_disconnectReasonName(StreamDisconnectReason r) {
    switch (r) {
        case STREAM_DISC_NONE:              return "none";
        case STREAM_DISC_CLIENT_CLOSED:     return "client_closed";
        case STREAM_DISC_IDLE_TIMEOUT:      return "idle_timeout";
        case STREAM_DISC_WRITE_STALL:       return "write_stall";
        case STREAM_DISC_RESTART_REQUESTED: return "restart_requested";
        case STREAM_DISC_WIFI_LOST:         return "wifi_lost";
        case STREAM_DISC_AUDIO_UNAVAILABLE: return "audio_unavailable";
        default:                            return "unknown";
    }
}

// ------------------------------------------------------------
// Format metadata helper
// ------------------------------------------------------------
const char* streamServer_defaultFormatName() {
    return (STREAM_WAV_ENABLE) ? "wav" : "l16";
}

// ------------------------------------------------------------
// Performance helper
// ------------------------------------------------------------
uint32_t streamServer_getTaskHighWaterMark() {
    return s_stream_task ? (uint32_t)uxTaskGetStackHighWaterMark(s_stream_task) : 0;
}

uint32_t streamServer_getRtspTaskHighWaterMark() {
    return s_rtsp_task ? (uint32_t)uxTaskGetStackHighWaterMark(s_rtsp_task) : 0;
}

// Fixed client registry: three HTTP/WS sessions and one RTSP session.
static constexpr int HTTP_SLOTS=3, TOTAL_SLOTS=4;
struct Session {
    bool active=false, stop=false;
    StreamTransport transport=STREAM_TRANSPORT_NONE;
    uint32_t id=0, started=0, tx=0, skipped=0;
    uint32_t ip=0;
};
static Session s_sessions[TOTAL_SLOTS];
static uint32_t s_nextId=0;
static uint16_t s_lagMs=170;
static portMUX_TYPE s_sessionLock=portMUX_INITIALIZER_UNLOCKED;
static void refreshActiveLocked() {
    int count=0; StreamTransport transport=STREAM_TRANSPORT_NONE;
    for(auto& s:s_sessions) if(s.active) {
        ++count;
        if(transport==STREAM_TRANSPORT_NONE) transport=s.transport;
        else if(transport!=s.transport) transport=STREAM_TRANSPORT_MULTIPLE;
    }
    g_stream_active=(count>0); g_stream_active_transport=transport;
}
static int claimSession(StreamTransport t, IPAddress ip) {
    portENTER_CRITICAL(&s_sessionLock);
    int slot=-1;
    if(!g_stream_stop_requested && g_rb_ok) {
        int begin=t==STREAM_TRANSPORT_RTSP?HTTP_SLOTS:0;
        int end=t==STREAM_TRANSPORT_RTSP?TOTAL_SLOTS:HTTP_SLOTS;
        for(int i=begin;i<end;++i) if(!s_sessions[i].active) { slot=i; break; }
        if(slot>=0) {
            Session& s=s_sessions[slot]; s=Session();
            s.active=true; s.transport=t; s.id=++s_nextId; s.started=millis(); s.ip=(uint32_t)ip;
            ++g_stream_connect_count;
            if(t==STREAM_TRANSPORT_RTSP) ++g_rtsp_connect_count; else ++g_http_connect_count;
            g_stream_session_started_ms=s.started;
            refreshActiveLocked();
        }
    }
    portEXIT_CRITICAL(&s_sessionLock);
    return slot;
}
static bool sessionStopped(int i) {
    portENTER_CRITICAL(&s_sessionLock);
    bool stop=g_stream_stop_requested||s_sessions[i].stop;
    portEXIT_CRITICAL(&s_sessionLock); return stop;
}
static void sessionProgress(int i, uint32_t bytes, uint64_t skipped) {
    portENTER_CRITICAL(&s_sessionLock);
    s_sessions[i].tx+=bytes; s_sessions[i].skipped+=(uint32_t)skipped;
    g_stream_tx_bytes+=bytes;
    portEXIT_CRITICAL(&s_sessionLock);
}
static uint16_t lagMs() {
    portENTER_CRITICAL(&s_sessionLock); uint16_t n=s_lagMs; portEXIT_CRITICAL(&s_sessionLock); return n;
}
bool streamServer_setLatency(uint16_t ms) {
    if(ms!=80 && ms!=170 && ms!=500) return false;
    portENTER_CRITICAL(&s_sessionLock); s_lagMs=ms; portEXIT_CRITICAL(&s_sessionLock); return true;
}
static void finishSession(int i, StreamDisconnectReason reason) {
    portENTER_CRITICAL(&s_sessionLock);
    Session& s=s_sessions[i];
    g_stream_last_session_tx_bytes=s.tx;
    g_stream_last_session_duration_ms=millis()-s.started;
    g_stream_last_transport=s.transport;
    g_stream_last_disconnect_reason=reason;
    if(s.transport==STREAM_TRANSPORT_RTSP) {
        g_rtsp_last_session_tx_bytes=s.tx; g_rtsp_last_session_duration_ms=g_stream_last_session_duration_ms;
        g_rtsp_last_disconnect_reason=reason; g_rtsp_streaming=false;
    }
    if(reason==STREAM_DISC_WRITE_STALL) {++g_stream_write_stalls; ++g_stream_timeout_count;}
    if(reason==STREAM_DISC_IDLE_TIMEOUT) ++g_stream_timeout_count;
    s=Session(); refreshActiveLocked();
    portEXIT_CRITICAL(&s_sessionLock);
}
bool streamServer_disconnect(uint32_t id) {
    portENTER_CRITICAL(&s_sessionLock);
    bool found=false;
    for(auto& s:s_sessions) if(s.active && (!id||s.id==id)) { s.stop=true; found=true; }
    portEXIT_CRITICAL(&s_sessionLock); return found;
}
String streamServer_clientsJson() {
    Session copy[TOTAL_SLOTS]; uint16_t latency;
    portENTER_CRITICAL(&s_sessionLock);
    memcpy(copy,s_sessions,sizeof(copy)); latency=s_lagMs;
    portEXIT_CRITICAL(&s_sessionLock);
    String out="{\"latency_ms\":"+String(latency)+",\"http_ready\":"+(s_httpReady?"true":"false")+",\"rtsp_ready\":"+(s_rtspReady?"true":"false")+",\"auth_enabled\":"+(streamAuthEnabled()?"true":"false")+",\"ws_token\":\""+(streamAuthEnabled()?String(streamAuthWsToken()):String(""))+"\",\"clients\":[";
    bool first=true;
    for(auto& s:copy) if(s.active) {
        if(!first) out+=",";
        first=false;
        out+="{\"id\":"+String(s.id)+",\"ip\":\""+IPAddress(s.ip).toString()+"\",\"protocol\":\""+streamServer_transportName(s.transport)+"\",\"seconds\":"+String((millis()-s.started)/1000)+",\"bytes\":"+String(s.tx)+",\"skipped_samples\":"+String(s.skipped)+"}";
    }
    out+="]}"; return out;
}
bool streamServer_requestStopAndWait(uint32_t timeout_ms) {
    portENTER_CRITICAL(&s_sessionLock); g_stream_stop_requested=true;
    for(auto& s:s_sessions) if(s.active) s.stop=true;
    portEXIT_CRITICAL(&s_sessionLock);
    uint32_t start=millis();
    while(g_stream_active && millis()-start<timeout_ms) delay(10);
    return !g_stream_active;
}
void streamServer_resume() {
    portENTER_CRITICAL(&s_sessionLock); g_stream_stop_requested=false; portEXIT_CRITICAL(&s_sessionLock);
}
// Bounded socket writes: never let a stalled reader indefinitely occupy a
// worker. A partial write is fatal after the deadline, rather than corrupting
// a WAV or RTP/WebSocket frame. No shared ring buffer is held during writes.
static bool writeBounded(WiFiClient& c,const uint8_t* p,size_t n,int slot=-1) {
    uint32_t start=millis();
    while(n && c.connected() && millis()-start<350) {
        if(slot>=0 && sessionStopped(slot)) return false;
        int sent=send(c.fd(),p,n,MSG_DONTWAIT);
        if(sent>0) { p+=sent; n-=sent; }
        else if(sent<0 && errno!=EAGAIN && errno!=EWOULDBLOCK && errno!=EINTR && errno!=ENOMEM) return false;
        else delay(2);
    }
    return n==0;
}
static bool writeText(WiFiClient& c,const String& s,int slot=-1) {return writeBounded(c,(const uint8_t*)s.c_str(),s.length(),slot);}
static void respond(WiFiClient& c,const char* status,const char* extra="") {
    writeText(c,String("HTTP/1.1 ")+status+"\r\n"+extra+"Content-Length: 0\r\nConnection: close\r\n\r\n"); c.stop();
}
static String rtsp_extractHeader(const char* req,const char* name);
static void makeWav(uint8_t* h,uint32_t rate) {
    const uint8_t base[44]={'R','I','F','F',255,255,255,255,'W','A','V','E','f','m','t',' ',16,0,0,0,1,0,1,0,0,0,0,0,0,0,0,0,2,0,16,0,'d','a','t','a',255,255,255,255};
    memcpy(h,base,44);
    uint32_t bytes=rate*2;
    for(int i=0;i<4;i++){h[24+i]=(uint8_t)(rate>>(8*i));h[28+i]=(uint8_t)(bytes>>(8*i));}
}
struct HttpJob { WiFiClient client; int slot; bool wav; bool ws; bool raw; };
static void httpWorker(void* arg) {
    HttpJob* job=(HttpJob*)arg; WiFiClient client=job->client; int slot=job->slot;
    bool wav=job->wav, ws=job->ws, raw=job->raw; delete job;
    StreamDisconnectReason reason=STREAM_DISC_CLIENT_CLOSED;
    uint64_t cursor=audioPipeline_liveCursor();
    uint32_t lastAudio=millis();
    int16_t pcm[256];
    bool ok=true;
    if(wav) {uint8_t hdr[44];makeWav(hdr,audioPipeline_getActiveSampleRateHz());ok=writeBounded(client,hdr,sizeof(hdr),slot);}
    while(ok && client.connected() && !sessionStopped(slot)) {
        if(WiFi.status()!=WL_CONNECTED) {reason=STREAM_DISC_WIFI_LOST;break;}
        // Browser WebSocket is receive-only; a client control frame terminates it.
        if(ws && client.available()) break;
        uint64_t skipped=0; size_t n=audioPipeline_read(cursor,pcm,256,lagMs(),skipped);
        if(!n) {
            if(millis()-lastAudio>3000) {reason=STREAM_DISC_IDLE_TIMEOUT;break;}
            delay(3);continue;
        }
        lastAudio=millis(); size_t bytes=n*2;
        if(raw) for(size_t i=0;i<n;++i){uint16_t v=pcm[i];pcm[i]=(int16_t)((v<<8)|(v>>8));}
        if(ws) {
            uint8_t h[4]={0x82,126,(uint8_t)(bytes>>8),(uint8_t)bytes};
            if(bytes<126){h[1]=(uint8_t)bytes;ok=writeBounded(client,h,2,slot);}
            else ok=writeBounded(client,h,4,slot);
        }
        if(ok) ok=writeBounded(client,(const uint8_t*)pcm,bytes,slot);
        if(ok) sessionProgress(slot,bytes,skipped);
        else {reason=STREAM_DISC_WRITE_STALL;break;}
        delay(1);
    }
    if(sessionStopped(slot)) reason=STREAM_DISC_RESTART_REQUESTED;
    client.stop();finishSession(slot,reason);vTaskDelete(nullptr);
}
static void acceptHttp(WiFiClient& c) {
    // Limit request headers and time spent on a slow client.
    char req[2048];size_t n=0;uint32_t start=millis();
    while(c.connected() && millis()-start<500 && n<sizeof(req)-1) {
        int b=c.read();if(b<0){delay(2);continue;}req[n++]=(char)b;
        if(n>=4 && memcmp(req+n-4,"\r\n\r\n",4)==0) break;
    }
    req[n]=0;
    if(n<4 || memcmp(req+n-4,"\r\n\r\n",4)!=0){respond(c,"408 Request Timeout");return;}
    char path[128]={};
    if(sscanf(req,"GET %127s",path)!=1){respond(c,"400 Bad Request");return;}
    String url(path);bool ws=url=="/ws"||url.startsWith("/ws?token=");
    bool wav=url=="/stream.wav"||(url=="/stream"&&STREAM_WAV_ENABLE);
    bool raw=url=="/stream.pcm"||(url=="/stream"&&!STREAM_WAV_ENABLE);
    if(!ws&&!wav&&!raw){respond(c,"404 Not Found");return;}
    bool auth=streamAuthHeader(rtsp_extractHeader(req,"Authorization"));
    if(ws && streamAuthEnabled()) auth=auth||url==String("/ws?token=")+streamAuthWsToken();
    if(!auth){respond(c,"401 Unauthorized","WWW-Authenticate: Basic realm=\"ESP32 microphone\"\r\n");return;}
    String response;
    if(ws) {
        String key=rtsp_extractHeader(req,"Sec-WebSocket-Key");
        String upgrade=rtsp_extractHeader(req,"Upgrade");upgrade.toLowerCase();
        if(key.length()!=24 || upgrade!="websocket"){respond(c,"400 Bad Request");return;}
        String joined=key+"258EAFA5-E914-47DA-95CA-C5AB0DC85B11";uint8_t digest[20];
        mbedtls_sha1_ret((const uint8_t*)joined.c_str(),joined.length(),digest);
        response="HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: "+streamAuthBase64(digest,sizeof(digest))+"\r\n\r\n";
    } else {
        String type=wav?String("audio/wav"):String("audio/L16; rate=")+audioPipeline_getActiveSampleRateHz()+"; channels=1";
        response="HTTP/1.1 200 OK\r\nContent-Type: "+type+"\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n";
    }
    int slot=claimSession(ws?STREAM_TRANSPORT_WS:STREAM_TRANSPORT_HTTP,c.remoteIP());
    if(slot<0){respond(c,"503 Service Unavailable","Retry-After: 1\r\n");return;}
    c.setNoDelay(true);
    if(!writeText(c,response,slot)){c.stop();finishSession(slot,STREAM_DISC_WRITE_STALL);return;}
    HttpJob* job=new(std::nothrow) HttpJob{c,slot,wav,ws,raw};
    if(!job || xTaskCreatePinnedToCore(httpWorker,"http_audio",4096,job,4,nullptr,STREAM_TASK_CORE)!=pdPASS) {
        delete job;c.stop();finishSession(slot,STREAM_DISC_AUDIO_UNAVAILABLE);
    }
}
void streamServer_taskBody(void*) {
    s_stream_server.begin();s_stream_server.setNoDelay(true);s_httpReady=true;
    LOGI("HTTP/WS listener started on :%d\n",STREAM_PORT);
    for(;;) {WiFiClient c=s_stream_server.available();if(c)acceptHttp(c);delay(5);}
}

// ------------------------------------------------------------
// RTSP/TCP helpers
// ------------------------------------------------------------

// Write exactly `len` bytes; retry on partial writes.  Returns false on failure.
static bool rtsp_writeAll(WiFiClient& client,const uint8_t* buf,size_t len) {
    return writeBounded(client,buf,len,HTTP_SLOTS);
}

static bool rtsp_headerNameMatches(const char* p, const char* name) {
    while (*name) {
        char a = *p++;
        char b = *name++;
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return false;
    }
    return *p == ':';
}

static String rtsp_extractHeader(const char* req, const char* name) {
    const char* line = req;
    while (line && *line) {
        const char* next = strstr(line, "\r\n");
        if (rtsp_headerNameMatches(line, name)) {
            const char* p = strchr(line, ':');
            if (!p) return String();
            ++p;
            while (*p == ' ' || *p == '\t') ++p;
            const char* end = next ? next : (line + strlen(line));
            String v;
            while (p < end) v += *p++;
            v.trim();
            return v;
        }
        if (!next) break;
        line = next + 2;
    }
    return String();
}

// Extract CSeq value from a raw RTSP request block.
static String rtsp_extractCSeq(const char* req) {
    String v = rtsp_extractHeader(req, "CSeq");
    return v.length() ? v : String("1");
}

static String rtsp_extractMethod(const char* req) {
    String m;
    const char* p = req;
    while (*p && *p != ' ' && *p != '\r' && *p != '\n' && m.length() < 16) {
        m += *p++;
    }
    return m;
}

// Send an RTSP RTP/AVP/TCP interleaved packet wrapping L16 PCM.
// The PCM data pointed to by `chunk` is byte-swapped in place (big-endian
// for network) then restored; caller must not use `chunk` after this call
// returns until the buffer is re-acquired from the ring buffer anyway.
static bool rtsp_sendRtpPacket(WiFiClient& client,
                                int16_t* chunk, size_t frames,
                                uint16_t& seqno, uint32_t& timestamp,
                                uint32_t ssrc) {
    const uint16_t payloadBytes = (uint16_t)(frames * sizeof(int16_t));
    const uint16_t rtpLen       = (uint16_t)(12 + payloadBytes);

    // RTSP interleaved framing: '$' channel(0) length(2 bytes big-endian)
    uint8_t framing[4];
    framing[0] = 0x24;
    framing[1] = 0x00;
    framing[2] = (uint8_t)((rtpLen >> 8) & 0xFF);
    framing[3] = (uint8_t)(rtpLen & 0xFF);

    // RTP header (RFC 3550)
    uint8_t hdr[12];
    hdr[0] = 0x80;           // V=2 P=0 X=0 CC=0
    hdr[1] = 96;             // M=0 PT=96 (dynamic, L16)
    hdr[2] = (uint8_t)((seqno >> 8) & 0xFF);
    hdr[3] = (uint8_t)(seqno & 0xFF);
    hdr[4] = (uint8_t)((timestamp >> 24) & 0xFF);
    hdr[5] = (uint8_t)((timestamp >> 16) & 0xFF);
    hdr[6] = (uint8_t)((timestamp >> 8) & 0xFF);
    hdr[7] = (uint8_t)(timestamp & 0xFF);
    hdr[8]  = (uint8_t)((ssrc >> 24) & 0xFF);
    hdr[9]  = (uint8_t)((ssrc >> 16) & 0xFF);
    hdr[10] = (uint8_t)((ssrc >> 8) & 0xFF);
    hdr[11] = (uint8_t)(ssrc & 0xFF);

    // L16 requires big-endian samples; swap in place.
    for (size_t i = 0; i < frames; ++i) {
        uint16_t s = (uint16_t)chunk[i];
        chunk[i] = (int16_t)((s << 8) | (s >> 8));
    }

    bool ok = rtsp_writeAll(client, framing, sizeof(framing)) &&
              rtsp_writeAll(client, hdr, sizeof(hdr)) &&
              rtsp_writeAll(client, (const uint8_t*)chunk, payloadBytes);

    seqno++;
    timestamp += (uint32_t)frames;
    return ok;
}

static bool rtsp_isMethodStart(uint8_t b) {
    return b == 'O' || b == 'D' || b == 'S' || b == 'P' || b == 'T' || b == 'G';
}

// Consume one RTSP interleaved binary frame sent by the client (usually RTCP on
// channel 1).  RTSP/TCP carries these as '$', channel, length_hi, length_lo,
// payload.  They are not RTSP text and must not be appended to parseBuf.
static bool rtsp_discardClientInterleavedFrame(WiFiClient& client) {
    if (client.available() < 4) return false;
    if (client.peek() != '$') return false;

    uint8_t hdr[4];
    for (size_t i = 0; i < sizeof(hdr); ++i) {
        int b = client.read();
        if (b < 0) return false;
        hdr[i] = (uint8_t)b;
    }
    uint16_t len = ((uint16_t)hdr[2] << 8) | hdr[3];
    uint16_t remaining = len;
    uint8_t scratch[64];
    uint32_t start = (uint32_t)millis();
    while (remaining > 0 && client.connected()) {
        int avail = client.available();
        if (avail <= 0) {
            if (((uint32_t)millis() - start) > 1000) return false;
            delay(1);
            continue;
        }
        size_t n = (size_t)avail;
        if (n > sizeof(scratch)) n = sizeof(scratch);
        if (n > remaining) n = remaining;
        int got = client.read(scratch, n);
        if (got <= 0) return false;
        remaining -= (uint16_t)got;
        yield();
    }
    LOGD("RTSP: discarded client interleaved frame ch=%u len=%u\n",
         (unsigned)hdr[1], (unsigned)len);
    return true;
}

// Handle one complete RTSP request block.  Returns true as long as the
// session should continue; false on TEARDOWN or unrecoverable error.
static bool rtsp_handleRequest(WiFiClient& client,
                               const char* req,
                               const char* deviceIp,
                               String& sessionId,
                               bool& playing) {
    String cseq = rtsp_extractCSeq(req);
    String method = rtsp_extractMethod(req);
    LOGI("RTSP request: %s CSeq=%s\n", method.c_str(), cseq.c_str());

    if(!streamAuthHeader(rtsp_extractHeader(req,"Authorization"))) {
        client.print("RTSP/1.0 401 Unauthorized\r\nCSeq: "+cseq+"\r\nWWW-Authenticate: Basic realm=\"ESP32 microphone\"\r\n\r\n");
        return true;
    }

    if (strncmp(req, "OPTIONS", 7) == 0) {
        client.print("RTSP/1.0 200 OK\r\n");
        client.print("CSeq: "); client.print(cseq); client.print("\r\n");
        client.print("Public: OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN, GET_PARAMETER\r\n\r\n");

    } else if (strncmp(req, "DESCRIBE", 8) == 0) {
        uint32_t sr = (uint32_t)audioPipeline_getActiveSampleRateHz();
        // Build SDP
        String sdp;
        sdp.reserve(256);
        sdp += "v=0\r\n";
        sdp += "o=- 0 0 IN IP4 "; sdp += deviceIp; sdp += "\r\n";
        sdp += "s=ESP32 Audio Streamer ("; sdp += sr; sdp += " Hz L16 mono)\r\n";
        sdp += "c=IN IP4 "; sdp += deviceIp; sdp += "\r\n";
        sdp += "t=0 0\r\n";
        sdp += "m=audio 0 RTP/AVP 96\r\n";
        sdp += "a=rtpmap:96 L16/"; sdp += sr; sdp += "/1\r\n";
        sdp += "a=control:track1\r\n";

        String contentBase = "rtsp://";
        contentBase += deviceIp; contentBase += ":"; contentBase += RTSP_PORT; contentBase += "/audio/";

        client.print("RTSP/1.0 200 OK\r\n");
        client.print("CSeq: "); client.print(cseq); client.print("\r\n");
        client.print("Content-Type: application/sdp\r\n");
        client.print("Content-Base: "); client.print(contentBase); client.print("\r\n");
        client.print("Content-Length: "); client.print((uint32_t)sdp.length()); client.print("\r\n\r\n");
        client.print(sdp);

    } else if (strncmp(req, "SETUP", 5) == 0) {
        String transport = rtsp_extractHeader(req, "Transport");
        LOGI("RTSP SETUP Transport: %s\n", transport.length() ? transport.c_str() : "(missing)");

        String transport_lc = transport;
        transport_lc.toLowerCase();
        const bool wantsTcp = transport_lc.indexOf("rtp/avp/tcp") >= 0 ||
                              transport_lc.indexOf("interleaved=") >= 0;
        if (!wantsTcp) {
            client.print("RTSP/1.0 461 Unsupported Transport\r\n");
            client.print("CSeq: "); client.print(cseq); client.print("\r\n");
            client.print("Connection: close\r\n\r\n");
            LOGW("RTSP SETUP rejected: client did not request RTP/AVP/TCP interleaved\n");
            return false;
        }

        // Generate a session ID for this client.
        char sid[12];
        snprintf(sid, sizeof(sid), "%09lu", (unsigned long)random(100000000L, 999999999L));
        sessionId = String(sid);

        client.print("RTSP/1.0 200 OK\r\n");
        client.print("CSeq: "); client.print(cseq); client.print("\r\n");
        client.print("Session: "); client.print(sessionId); client.print(";timeout=60\r\n");
        client.print("Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n");

    } else if (strncmp(req, "PLAY", 4) == 0) {
        if (!sessionId.length()) {
            client.print("RTSP/1.0 454 Session Not Found\r\n");
            client.print("CSeq: "); client.print(cseq); client.print("\r\n\r\n");
            return false;
        }
        client.print("RTSP/1.0 200 OK\r\n");
        client.print("CSeq: "); client.print(cseq); client.print("\r\n");
        client.print("Session: "); client.print(sessionId); client.print("\r\n");
        client.print("Range: npt=0.000-\r\n");
        // RFC 2326 §12.33: RTP-Info is required in PLAY responses so clients
        // (e.g. VLC) know the initial RTP sequence number and timestamp.
        client.print("RTP-Info: url=rtsp://");
        client.print(deviceIp);
        client.print(":"); client.print(RTSP_PORT);
        client.print("/audio/track1;seq=0;rtptime=0\r\n\r\n");
        playing = true;
        g_rtsp_streaming = true;
        LOGI("RTSP PLAY: client=%s session=%s\n",
             client.remoteIP().toString().c_str(), sessionId.c_str());

    } else if (strncmp(req, "TEARDOWN", 8) == 0) {
        client.print("RTSP/1.0 200 OK\r\n");
        client.print("CSeq: "); client.print(cseq); client.print("\r\n");
        client.print("Session: "); client.print(sessionId); client.print("\r\n\r\n");
        playing = false;
        g_rtsp_streaming = false;
        LOGI("RTSP TEARDOWN: client=%s\n", client.remoteIP().toString().c_str());
        return false;  // session done

    } else if (strncmp(req, "GET_PARAMETER", 13) == 0) {
        // Many clients send this as a keep-alive.
        client.print("RTSP/1.0 200 OK\r\n");
        client.print("CSeq: "); client.print(cseq); client.print("\r\n\r\n");

    } else {
        client.print("RTSP/1.0 501 Not Implemented\r\n");
        client.print("CSeq: "); client.print(cseq); client.print("\r\n\r\n");
        LOGW("RTSP unknown method from %s\n", client.remoteIP().toString().c_str());
    }

    return true;  // session continues
}

// ------------------------------------------------------------
// RTSP server task
// ------------------------------------------------------------
void streamServer_rtspTaskBody(void* /*arg*/) {
#if RTSP_PORT == 0
    LOGI("RTSP server disabled (RTSP_PORT=0)\n");
    vTaskDelete(nullptr);
    return;
#endif

    s_rtsp_server.begin();
    s_rtsp_server.setNoDelay(true);
    s_rtspReady=true;
    LOGI("RTSP server started on :%d\n", (int)RTSP_PORT);

    // Per-client RTSP parse buffer
    static uint8_t parseBuf[1024];

    for (;;) {
        // --------------------------------------------------------
        // Accept phase: wait for an incoming TCP connection.
        // --------------------------------------------------------
        WiFiClient client = s_rtsp_server.available();
        if (!client) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        int slot=claimSession(STREAM_TRANSPORT_RTSP,client.remoteIP());
        if(slot<0){client.stop();delay(10);continue;}
        client.setNoDelay(true);
        uint64_t cursor=audioPipeline_liveCursor();
        uint32_t lastAudio=millis();
        StreamDisconnectReason reason=STREAM_DISC_CLIENT_CLOSED;
        int16_t pcm[256];

        char deviceIp[16] = "";
        {
            IPAddress ip = WiFi.localIP();
            snprintf(deviceIp, sizeof(deviceIp), "%d.%d.%d.%d",
                     ip[0], ip[1], ip[2], ip[3]);
        }

        String sessionId;
        bool playing = false;

        // RTP state
        uint16_t rtpSeqno    = 0;
        uint32_t rtpTimestamp = 0;
        const uint32_t rtpSSRC = 0x45535033UL;  // "ESP3"

        int    parseBufPos  = 0;
        uint32_t lastActivity = (uint32_t)millis();

        String clientIp = client.remoteIP().toString();
        LOGI("RTSP client connected: %s\n", clientIp.c_str());

        // --------------------------------------------------------
        // Session loop: interleave RTSP control parsing + RTP audio
        // --------------------------------------------------------
        bool sessionOk = true;


        while (sessionOk && client.connected() && !sessionStopped(slot)) {
            // Wi-Fi loss check
            if (WiFi.status() != WL_CONNECTED) {
                LOGW("RTSP: Wi-Fi lost mid-session\n");
                reason = STREAM_DISC_WIFI_LOST;
                break;
            }

            // ---- RTSP command parsing ----
            // RTSP/TCP can also carry client->server interleaved binary frames
            // (typically RTCP receiver reports).  Keep those out of the text
            // request parser or they can be mistaken for malformed RTSP.
            while (client.connected() && client.available() && parseBufPos < (int)sizeof(parseBuf) - 1) {
                int next = client.peek();
                if (next < 0) break;

                if (parseBufPos == 0 && next == '$') {
                    if (!rtsp_discardClientInterleavedFrame(client)) break;
                    lastActivity = (uint32_t)millis();
                    continue;
                }

                if (parseBufPos == 0 && !rtsp_isMethodStart((uint8_t)next)) {
                    // Drop noise defensively until a plausible RTSP method
                    // starts.  This also recovers from partial binary garbage.
                    (void)client.read();
                    lastActivity = (uint32_t)millis();
                    continue;
                }

                parseBuf[parseBufPos++] = (uint8_t)client.read();
                lastActivity = (uint32_t)millis();
            }

            // Look for end of RTSP header block (\r\n\r\n)
            parseBuf[parseBufPos] = '\0';
            char* endHdr = strstr((char*)parseBuf, "\r\n\r\n");
            if (endHdr) {
                *endHdr = '\0';
                bool wasPlaying=playing;
                sessionOk = rtsp_handleRequest(client, (const char*)parseBuf,
                                               deviceIp, sessionId, playing);
                if(playing&&!wasPlaying){cursor=audioPipeline_liveCursor();lastAudio=millis();}
                // Consume the header from the buffer.
                int consumed = (int)(endHdr - (char*)parseBuf) + 4;
                if (consumed < parseBufPos) {
                    memmove(parseBuf, parseBuf + consumed, parseBufPos - consumed);
                    parseBufPos -= consumed;
                } else {
                    parseBufPos = 0;
                }
                lastActivity = (uint32_t)millis();
            }

            // Buffer overflow guard
            if (parseBufPos >= (int)sizeof(parseBuf) - 1) {
                LOGW("RTSP: parse buffer overflow, resetting\n");
                parseBufPos = 0;
            }

            // Inactivity timeout for non-playing clients (e.g. stuck at SETUP)
            if (!playing &&
                ((uint32_t)millis() - lastActivity) > (uint32_t)RTSP_SETUP_TIMEOUT_MS) {
                LOGW("RTSP: inactivity timeout before PLAY\n");
                reason = STREAM_DISC_IDLE_TIMEOUT;
                break;
            }

            // ---- RTP audio (only when client sent PLAY) ----
            if (!playing || !g_rb_ok) {
                delay(5);
                continue;
            }

            uint64_t skipped=0;
            size_t frames=audioPipeline_read(cursor,pcm,256,lagMs(),skipped);
            if(!frames){if(millis()-lastAudio>3000){reason=STREAM_DISC_IDLE_TIMEOUT;break;}delay(3);continue;}
            lastAudio=millis();
            // The RTP timestamp advances over discarded stale samples.
            rtpTimestamp+=(uint32_t)skipped;
            if(!rtsp_sendRtpPacket(client,pcm,frames,rtpSeqno,rtpTimestamp,rtpSSRC)){
                reason=STREAM_DISC_WRITE_STALL;break;
            }
            sessionProgress(slot,(uint32_t)(frames*2),skipped);
            delay(1);
        }
        if(sessionStopped(slot)) reason=STREAM_DISC_RESTART_REQUESTED;
        client.stop();
        finishSession(slot,reason);
        LOGI("RTSP session ended: client=%s reason=%s\n",clientIp.c_str(),streamServer_disconnectReasonName(reason));

        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

// ------------------------------------------------------------
// Public init (called from setup())
// ------------------------------------------------------------
bool streamServer_init() {
    if (!g_i2s_ok || !g_rb_ok) {
        LOGW("Audio pipeline not ready; stream server will respond with 503\n");
        // Still start the server so clients get a proper error instead of a
        // connection refused.
    }

    BaseType_t rc = xTaskCreatePinnedToCore(
        streamServer_taskBody,
        "stream_srv",
        STREAM_TASK_STACK_WORDS,
        nullptr,
        STREAM_TASK_PRIORITY,
        &s_stream_task,
        STREAM_TASK_CORE
    );

    if (rc != pdPASS) {
        LOGE("Failed to create stream server task (err %d)\n", (int)rc);
        return false;
    }
    LOGI("Stream server task created (core %d, prio %d)\n",
         (int)STREAM_TASK_CORE, (int)STREAM_TASK_PRIORITY);

#if RTSP_PORT != 0
    BaseType_t rcR = xTaskCreatePinnedToCore(
        streamServer_rtspTaskBody,
        "rtsp_srv",
        RTSP_TASK_STACK_WORDS,
        nullptr,
        RTSP_TASK_PRIORITY,
        &s_rtsp_task,
        RTSP_TASK_CORE
    );

    if (rcR != pdPASS) {
        LOGE("Failed to create RTSP server task (err %d)\n", (int)rcR);
        // Non-fatal: HTTP stream still works.
    } else {
        LOGI("RTSP server task created (core %d, prio %d)\n",
             (int)RTSP_TASK_CORE, (int)RTSP_TASK_PRIORITY);
    }
#endif

    return true;
}
