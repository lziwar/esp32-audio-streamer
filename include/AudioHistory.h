#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

// Single producer, independent cursors. Caller serializes access.
class AudioHistory {
    int16_t* data_ = nullptr;
    size_t capacity_ = 0;
    uint64_t end_ = 0;
public:
    void reset(int16_t* data, size_t capacity) { data_=data; capacity_=capacity; end_=0; }
    uint64_t end() const { return end_; }
    void write(const int16_t* src, size_t n) {
        if (!capacity_) return;
        if(n>capacity_) { size_t skip=n-capacity_; src+=skip; end_+=skip; n=capacity_; }
        size_t at=end_%capacity_, first=capacity_-at;
        if(first>n) first=n;
        memcpy(data_+at,src,first*sizeof(int16_t));
        if(n>first) memcpy(data_,src+first,(n-first)*sizeof(int16_t));
        end_+=n;
    }
    size_t read(uint64_t& cursor, int16_t* dst, size_t n, size_t maxLag, uint64_t& skipped) const {
        skipped=0;
        if (!capacity_ || cursor>end_) { cursor=end_; return 0; }
        size_t limit=maxLag<capacity_?maxLag:capacity_;
        if (end_-cursor>limit) { skipped=end_-cursor-limit; cursor=end_-limit; }
        size_t available=(size_t)(end_-cursor);
        if(n>available) n=available;
        size_t at=cursor%capacity_, first=capacity_-at;
        if(first>n) first=n;
        memcpy(dst,data_+at,first*sizeof(int16_t));
        if(n>first) memcpy(dst+first,data_,(n-first)*sizeof(int16_t));
        cursor+=n;
        return n;
    }
};
