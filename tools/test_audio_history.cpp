#include "AudioHistory.h"
#include <cassert>
int main(){
    int16_t storage[8], out[8]; AudioHistory h;h.reset(storage,8);
    uint64_t a=h.end(),b=h.end(),skipped;
    const int16_t samples[]={1,2,3,4,5,6};
    h.write(samples,6);
    assert(h.read(a,out,2,8,skipped)==2&&out[0]==1&&out[1]==2&&!skipped);
    assert(h.read(b,out,3,8,skipped)==3&&out[0]==1&&out[2]==3&&!skipped);
    h.write(samples,6);
    assert(h.read(a,out,8,4,skipped)==4&&skipped==6&&out[0]==3&&out[3]==6);
    assert(h.read(b,out,8,8,skipped)==8&&skipped==1&&out[0]==5&&out[7]==6);
    assert(h.read(a,out,8,8,skipped)==0&&!skipped);
    h.reset(storage,8);assert(h.read(a,out,8,8,skipped)==0&&a==0);
}
