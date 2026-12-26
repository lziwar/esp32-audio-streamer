#include "StreamPackets.h"
#include <cassert>
#include <cstring>
int main(){
    const int16_t pcm[]={0x1234,-2,-32768,32767};
    uint8_t out[1050];
    const uint8_t ws[]={0x82,8,0x34,0x12,0xfe,0xff,0,0x80,0xff,0x7f};
    assert(pcmWebSocketPacket(out,sizeof(out),pcm,4)==sizeof(ws));
    assert(!memcmp(out,ws,sizeof(ws)));
    const uint8_t rtp[]={36,0,0,20,0x80,96,0xab,0xcd,1,2,3,4,0x45,0x53,0x50,0x33,0x12,0x34,0xff,0xfe,0x80,0,0x7f,0xff};
    assert(pcmRtpPacket(out,sizeof(out),pcm,4,0xabcd,0x01020304,0x45535033)==sizeof(rtp));
    assert(!memcmp(out,rtp,sizeof(rtp)));
    int16_t more[512]={};
    assert(pcmWebSocketPacket(out,sizeof(out),more,512)==1028);
    assert(out[1]==126&&out[2]==4&&out[3]==0);
    assert(pcmRtpPacket(out,sizeof(out),more,512,0,0,0)==1040);
    assert(out[2]==4&&out[3]==12);
    assert(!pcmRtpPacket(out,100,more,512,0,0,0));
    assert(!pcmWebSocketPacket(out,100,more,512));
}
