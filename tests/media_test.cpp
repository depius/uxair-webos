#include "h264.h"
#include "audio.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <random>
static std::vector<uint8_t> file(const char *name) {
    std::ifstream f(name,std::ios::binary);
    assert(f.good());return std::vector<uint8_t>(std::istreambuf_iterator<char>(f),{});
}
int main(int argc,char **argv) {
    assert(argc==7);
    auto landscape=file(argv[1]);auto portrait=file(argv[2]);
    auto a=inspect_h264(landscape.data(),landscape.size());
    assert(a.valid&&a.keyframe&&a.picture&&a.width==1280&&a.height==720&&!a.configuration.empty());
    auto b=inspect_h264(portrait.data(),portrait.size());
    assert(b.valid&&b.width==720&&b.height==1280);
    auto full_hd=file(argv[4]),full_hd_portrait=file(argv[5]),unsupported=file(argv[6]);
    auto c=inspect_h264(full_hd.data(),full_hd.size());
    auto d=inspect_h264(full_hd_portrait.data(),full_hd_portrait.size());
    assert(c.valid&&c.width==1920&&c.height==1080);
    assert(d.valid&&d.width==1080&&d.height==1920);
    assert(!inspect_h264(unsupported.data(),unsupported.size()).valid);
    assert(!inspect_h264(nullptr,0).valid);
    uint8_t broken[]={0,0,0,1,0x67,0xff};assert(!inspect_h264(broken,sizeof(broken)).valid);
    // Truncated SPS and malformed network data must never read outside the packet.
    for(size_t n=0;n<64;++n) inspect_h264(landscape.data(),n);
    std::mt19937 rng(12345);
    for(int i=0;i<10000;++i) {
        std::vector<uint8_t> noise(rng()%512);
        for(auto& c:noise)c=rng();
        if(noise.size()>5){noise[0]=noise[1]=noise[2]=0;noise[3]=1;noise[4]=0x67;}
        inspect_h264(noise.data(),noise.size());
    }
    AudioDecoder decoder;
    const std::vector<uint8_t> raw={0,0,0xff,0x7f,0,0x80,0,0};
    auto pcm=raw;
    const auto* raw_storage=pcm.data();
    assert(decoder.decode(1,pcm) && pcm==raw && pcm.data()==raw_storage);
    pcm.resize(3);
    assert(!decoder.decode(1,pcm));
    for(unsigned invalid:{0u,9u,10u,255u}) assert(!decoder.decode(invalid,pcm));
    auto adts=file(argv[3]);
    size_t pos=0,total=0,packets=0;
    std::vector<uint8_t> first_packet, first_pcm;
    while(pos+7<=adts.size()) {
        const uint8_t *p=adts.data()+pos;
        size_t len=((p[3]&3)<<11)|(p[4]<<3)|(p[5]>>5);
        size_t hdr=p[1]&1?7:9;assert(len>hdr&&pos+len<=adts.size());
        pcm.assign(p+hdr,p+len);
        if (!packets) first_packet=pcm;
        assert(decoder.decode(4,pcm));
        if (!packets) first_pcm=pcm;
        assert(pcm.size()%4==0);total+=pcm.size()/4;++packets;pos+=len;
    }
    assert(total>=44100&&total<47000&&packets>40 && !first_pcm.empty());
    // Each compressed stream after a PCM interval must start with a clean
    // transform history and sample clock, even without an intervening teardown.
    for (unsigned session=0;session<64;++session) {
        if (session%2) decoder.reset();
        pcm=raw;
        assert(decoder.decode(1,pcm) && pcm==raw);
        pcm=first_packet;
        assert(decoder.decode(4,pcm) && pcm==first_pcm);
    }
    decoder.reset();
    printf("PASS: H.264 720p/1080p landscape/portrait, unsupported/malformed input, PCM and AAC-LC (%zu samples)\n",total);
}
