#pragma once
#include <stddef.h>
#include <stdint.h>

// Write the complete wire frame into a caller-owned buffer. A single
// bounded socket write avoids several TCP packets per small audio block.
inline size_t pcmWebSocketPacket(uint8_t* out,size_t cap,const int16_t* pcm,size_t frames){
    if(frames>32767)return 0;
    size_t bytes=frames*2,h=bytes<126?2:4;
    if(cap<h+bytes||!frames)return 0;
    out[0]=0x82;out[1]=h==2?(uint8_t)bytes:126;
    if(h==4){out[2]=bytes>>8;out[3]=bytes;}
    for(size_t i=0;i<frames;++i){uint16_t v=pcm[i];out[h+2*i]=v;out[h+2*i+1]=v>>8;}
    return h+bytes;
}
inline size_t pcmRtpPacket(uint8_t* out,size_t cap,const int16_t* pcm,size_t frames,
                          uint16_t seq,uint32_t timestamp,uint32_t ssrc){
    if(frames>32761||!frames||cap<16+frames*2)return 0;
    uint16_t len=12+frames*2;
    out[0]='$';out[1]=0;out[2]=len>>8;out[3]=len;
    out[4]=0x80;out[5]=96;out[6]=seq>>8;out[7]=seq;
    for(int i=0;i<4;++i){out[8+i]=timestamp>>(24-8*i);out[12+i]=ssrc>>(24-8*i);}
    for(size_t i=0;i<frames;++i){uint16_t v=pcm[i];out[16+2*i]=v>>8;out[17+2*i]=v;}
    return 16+frames*2;
}
