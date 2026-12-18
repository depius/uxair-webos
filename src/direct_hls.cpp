#include "direct_hls.h"
#include "audio.h"
#include "h264.h"
#include "hevc_stream.h"
#include "hevc_sample.h"
#include "hls_relay.h"

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/bsf.h>
#include <libavutil/mem.h>
#include <libavutil/dict.h>
#include <libavutil/mathematics.h>
#include <libavutil/log.h>
#include <libavutil/intreadwrite.h>
}

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <map>

namespace {
constexpr int64_t second = 1000000000;
constexpr size_t max_segment_bytes = 8 * 1024 * 1024;
constexpr size_t max_packet_bytes = hevc_probe::kMaxAccessUnit;
// Allow rounding to ordinary fragmented MP4 timescales at 30 fps.
constexpr int64_t hevc_uhd_min_frame_ns = int64_t(second / direct_hevc_uhd_max_fps) - 84000;
constexpr size_t max_segment_packets = 1152;
thread_local unsigned* timestamp_warnings = nullptr;

void hls_ffmpeg_log(void* object, int level, const char* format, va_list args) {
    if (timestamp_warnings && level == AV_LOG_WARNING &&
        std::strncmp(format, "Invalid timestamps stream=", sizeof("Invalid timestamps stream=")-1) == 0) {
        ++*timestamp_warnings;
        return;
    }
    av_log_default_callback(object, level, format, args);
}

struct TimestampWarnings {
    unsigned* previous = timestamp_warnings;
    explicit TimestampWarnings(unsigned& count) { timestamp_warnings = &count; }
    ~TimestampWarnings() { timestamp_warnings = previous; }
};

bool starts(const std::string& value, const char* prefix) {
    return value.compare(0, std::strlen(prefix), prefix) == 0;
}

bool decimal(const std::string& value, double& number) {
    if (value.empty() || value.find_first_not_of("0123456789.") != std::string::npos) return false;
    char* end = nullptr;
    number = std::strtod(value.c_str(), &end);
    return end == value.c_str() + value.size() && std::isfinite(number);
}

std::string attribute(const std::string& line, const char* key) {
    const auto colon = line.find(':');
    size_t pos = colon + 1;
    while (pos < line.size()) {
        const auto equal = line.find('=', pos);
        if (equal == std::string::npos) break;
        const bool quoted = equal + 1 < line.size() && line[equal + 1] == '"';
        const size_t first = equal + (quoted ? 2 : 1);
        const auto end = line.find(quoted ? '"' : ',', first);
        if (quoted && end == std::string::npos) break;
        if (line.compare(pos, equal - pos, key) == 0) return line.substr(first, end - first);
        if (end == std::string::npos) break;
        pos = end + (quoted ? 2 : 1);
    }
    return {};
}

// YouTube's condensed URLs encode a sequence of path parameter values.
static std::string expand_yt_segment(const std::string& base,
                                     const std::string& prefix,
                                     const std::vector<std::string>& params,
                                     const std::string& line) {
    if (base.compare(0,8,"https://") != 0 || !direct_uri_valid(base) ||
        base.find('?') != std::string::npos || params.empty() ||
        prefix.empty() || !starts(line,prefix.c_str())) return {};
    std::string url=base;
    if(url.back()!='/') url+='/';
    size_t pos=prefix.size();
    for(size_t i=0;i<params.size();++i) {
        const auto end=i+1==params.size()?line.size():line.find('/',pos);
        if(end==std::string::npos || end<=pos || params[i].empty()) return {};
        const auto value=line.substr(pos,end-pos);
        if(value=="." || value==".." || value.find_first_of("\\#")!=std::string::npos) return {};
        url+=params[i]+"/"+value;
        if(i+1<params.size()) url+='/';
        pos=end+1;
        if(url.size()>4096) return {};
    }
    return direct_uri_valid(url)?url:std::string();
}

struct VariantCapability {
    double peak=0, average=0, fps=0;
    int width=0, height=0;
    const char* codec="undeclared";
    const char* rejection=nullptr;
    unsigned confidence=1;
};

VariantCapability b7_variant_capability(const std::string& tag) {
    VariantCapability variant;
    const auto reject=[&](const char* reason) {
        variant.rejection=reason;
        return variant;
    };
    const auto codecs=attribute(tag,"CODECS");
    bool hevc_possible=codecs.empty();
    if(!codecs.empty()) {
        const auto trim=[](const std::string& codec) {
            const auto start=codec.find_first_not_of(" \t");
            return start==std::string::npos?std::string():
                codec.substr(start,codec.find_last_not_of(" \t")-start+1);
        };
        const auto comma=codecs.find(',');
        for(size_t index=0;index<codecs.size();) {
            const size_t end=codecs.find(',',index);
            const auto codec=trim(codecs.substr(index,end-index));
            if(starts(codec,"av01.")||codec=="av01") {
                variant.codec="av1";
                return reject("unsupported-video-codec");
            }
            if(end==std::string::npos) break;
            index=end+1;
        }
        if(comma!=std::string::npos && codecs.find(',',comma+1)!=std::string::npos)
            return reject("multiple-codecs");
        const auto first=trim(codecs.substr(0,comma));
        const auto other=comma==std::string::npos?std::string():trim(codecs.substr(comma+1));
        const auto avc=[](const std::string& codec) {return starts(codec,"avc1.")||starts(codec,"avc3.");};
        const auto hevc=[](const std::string& codec) {return starts(codec,"hvc1.")||starts(codec,"hev1.");};
        const bool video_first=avc(first)||hevc(first);
        const auto& video=video_first?first:other;
        const auto& audio=video_first?other:first;
        if(avc(audio)||hevc(audio)) return reject("multiple-video-codecs");
        if(avc(video)) {
            variant.codec="h264";
            if(video.size()!=11 || video.find_first_not_of("0123456789abcdefABCDEF",5)!=std::string::npos)
                return reject("malformed-avc-codec");
            const auto profile=std::strtoul(video.substr(5,2).c_str(),nullptr,16);
            if(profile!=66&&profile!=77&&profile!=88&&profile!=100)
                return reject("unsupported-avc-profile");
        } else if(hevc(video)) {
            variant.codec="hevc";
            hevc_possible=starts(video,"hvc1.1.")||starts(video,"hev1.1.");
            if(!hevc_possible) return reject("unsupported-hevc-profile");
        } else {
            if(starts(first,"vp09.")||starts(other,"vp09.")) variant.codec="vp9";
            return reject("unsupported-video-codec");
        }
        const bool supported_audio=audio.empty()||audio=="mp4a.40.2"||audio=="mp4a.40.5"||audio=="mp4a.40.29"||
            audio=="mp4a.40.34"||audio=="mp4a.6B"||audio=="mp4a.6b"||audio=="mp4a.69"||
            audio=="mp3"||audio=="ac-3"||audio=="ec-3"||audio=="fLaC"||audio=="alac"||audio=="opus"||audio=="Opus";
        if(!supported_audio) return reject("unsupported-audio-codec");
        variant.confidence=2;
    }
    const auto range=attribute(tag,"VIDEO-RANGE");
    if(!range.empty() && range!="SDR") return reject("unsupported-video-range");
    if(!attribute(tag,"VIDEO").empty()) return reject("separate-video");
    const auto resolution=attribute(tag,"RESOLUTION");
    bool uhd=false;
    if(!resolution.empty()) {
        const auto divider=resolution.find('x');
        double width=0,height=0;
        if(divider==std::string::npos || !decimal(resolution.substr(0,divider),width) ||
           !decimal(resolution.substr(divider+1),height) || width<1 || height<1 ||
           width!=std::floor(width) || height!=std::floor(height) ||
           width>direct_hevc_max_width || height>direct_hevc_max_height)
            return reject("unsupported-resolution");
        variant.width=int(width);
        variant.height=int(height);
        uhd=direct_hevc_uhd(variant.width,variant.height);
        if(uhd&&!hevc_possible) return reject("unsupported-resolution");
    }
    const auto frame_rate=attribute(tag,"FRAME-RATE");
    if(!frame_rate.empty() && (!decimal(frame_rate,variant.fps) ||
       variant.fps<=0 || variant.fps>(uhd?direct_hevc_uhd_max_fps:60)))
        return reject("unsupported-frame-rate");
    if(!decimal(attribute(tag,"BANDWIDTH"),variant.peak) || variant.peak<=0 || variant.peak>20000000)
        return reject("unsupported-bandwidth");
    const auto average=attribute(tag,"AVERAGE-BANDWIDTH");
    variant.average=variant.peak;
    if(!average.empty() && (!decimal(average,variant.average) || variant.average<=0 || variant.average>variant.peak))
        return reject("invalid-average-bandwidth");
    return variant;
}

bool parse_range(const std::string& value, HlsRange& range) {
    const auto separator=value.find('@');
    if (!hls_decimal_integer(value.substr(0,separator),range.length) || !range.length) return false;
    range.offset=UINT64_MAX; // resolved against the preceding media subrange once its URI is known
    return separator==std::string::npos ||
        (hls_decimal_integer(value.substr(separator+1),range.offset) && range.offset!=UINT64_MAX);
}

bool resolve_range(HlsRange& range, const std::string& uri, const std::vector<DirectSegment>& segments) {
    if (!range.length) return true;
    if (range.offset==UINT64_MAX) {
        if (segments.empty() || segments.back().url!=uri || !segments.back().range.length) return false;
        const auto& last=segments.back().range;
        range.offset=last.offset+last.length;
    }
    return range.length<=max_segment_bytes && range.offset<=uint64_t(INT64_MAX)-range.length;
}

bool map_attributes(const std::string& line, std::string& uri, HlsRange& range) {
    bool have_range=false;
    for (size_t at=line.find(':')+1; at<line.size();) {
        const auto equal=line.find('=',at);
        if (equal==std::string::npos || equal==at || equal+1==line.size()) return false;
        const auto name=line.substr(at,equal-at);
        const bool quoted=line[equal+1]=='"';
        const auto begin=equal+(quoted?2:1);
        auto end=line.find(quoted?'"':',',begin);
        if (quoted && end==std::string::npos) return false;
        if (end==std::string::npos) end=line.size();
        const auto value=line.substr(begin,end-begin);
        if (name=="URI") {
            if (!quoted||!uri.empty()||value.empty()) return false;
            uri=value;
        } else if (name=="BYTERANGE") {
            if (!quoted||have_range||!parse_range(value,range)) return false;
            have_range=true;
        }
        at=end+unsigned(quoted);
        if (at==line.size()) break;
        if (line[at]!=',' || ++at==line.size()) return false;
    }
    return !uri.empty();
}

struct SegmentReader {
    const std::string& init;
    const std::string& data;
    const std::atomic<bool>& cancelled;
    size_t offset = 0;

    SegmentReader(const std::string& prefix, const std::string& bytes, const std::atomic<bool>& cancelled)
        : init(prefix), data(bytes), cancelled(cancelled) {}

    size_t size() const { return init.size()+data.size(); }

    static int read(void* opaque, uint8_t* dst, int length) {
        auto& reader = *static_cast<SegmentReader*>(opaque);
        if (reader.cancelled) return AVERROR_EXIT;
        const bool in_init=reader.offset<reader.init.size();
        const auto& part=in_init?reader.init:reader.data;
        const size_t start=in_init?reader.offset:reader.offset-reader.init.size();
        const size_t count = std::min(size_t(length), part.size() - start);
        if (!count) return AVERROR_EOF;
        std::memcpy(dst, part.data() + start, count);
        reader.offset += count;
        return int(count);
    }

    static int interrupted(void* opaque) { return static_cast<SegmentReader*>(opaque)->cancelled.load(); }
    static int64_t seek(void* opaque, int64_t offset, int whence) {
        auto& reader=*static_cast<SegmentReader*>(opaque);
        if (reader.cancelled) return AVERROR_EXIT;
        const int64_t size=reader.size();
        if (whence==AVSEEK_SIZE) return size;
        whence&=~AVSEEK_FORCE;
        if (whence!=SEEK_SET&&whence!=SEEK_CUR&&whence!=SEEK_END) return AVERROR(EINVAL);
        const int64_t base=whence==SEEK_SET?0:whence==SEEK_CUR?int64_t(reader.offset):size;
        if (offset< -base||offset>size-base) return AVERROR(EINVAL);
        return reader.offset=size_t(base+offset);
    }
};

struct Demuxer {
    AVFormatContext* format = nullptr;
    AVIOContext* io = nullptr;
    AVPacket* packet = nullptr;
    AVBSFContext* annex_b = nullptr;

    ~Demuxer() {
        av_packet_free(&packet);
        av_bsf_free(&annex_b);
        avformat_close_input(&format);
        if (io) av_freep(&io->buffer);
        avio_context_free(&io);
    }

    bool open(SegmentReader& reader, bool mp4, bool pes_video) {
        const auto* input = av_find_input_format(mp4?"mov":"mpegts");
        if (!input) return false;
        auto* buffer = static_cast<uint8_t*>(av_malloc(16384));
        if (!buffer) return false;
        io = avio_alloc_context(buffer, 16384, 0, &reader, SegmentReader::read, nullptr, mp4?SegmentReader::seek:nullptr);
        if (!io) { av_free(buffer); return false; }
        format = avformat_alloc_context();
        if (!format) return false;
        format->pb = io;
        // Keep explicit PES timestamps. FFmpeg's generic timestamp fill-in
        // can move DTS backwards after a BipBop B frame, even though the
        // original PES decode times are ordered. AAC uses its own sample clock.
        format->flags |= AVFMT_FLAG_CUSTOM_IO | AVFMT_FLAG_NOFILLIN;
        // For a split video-only TS the original PES may carry timestamps
        // which the H.264 parser loses when it splits the access unit.
        if(pes_video) format->flags |= AVFMT_FLAG_NOPARSE;
        format->max_streams = 8;
        format->probesize = 128 * 1024;
        format->max_probe_packets = 64;
        format->interrupt_callback = {SegmentReader::interrupted, &reader};
        // A MOV reference can never open a path, device or URL on its own.
        if (mp4) format->io_open=[](AVFormatContext*,AVIOContext**,const char*,int,AVDictionary**) {
            return AVERROR(EPERM);
        };
        AVDictionary* options=nullptr;
        if(mp4) {
            av_dict_set(&options,"use_tfdt","1",0);
            av_dict_set(&options,"use_mfra_for","0",0);
        }
        const int opened=avformat_open_input(&format,nullptr,input,&options);
        av_dict_free(&options);
        return opened==0 && (packet=av_packet_alloc());
    }

    bool init_video(const AVStream& stream) {
        if (!annex_b) {
            const auto* filter=av_bsf_get_by_name(stream.codecpar->codec_id==AV_CODEC_ID_HEVC?
                                                 "hevc_mp4toannexb":"h264_mp4toannexb");
            if (!filter||av_bsf_alloc(filter,&annex_b)<0||
                avcodec_parameters_copy(annex_b->par_in,stream.codecpar)<0) return false;
            annex_b->time_base_in=stream.time_base;
            if (av_bsf_init(annex_b)<0) return false;
        }
        return true;
    }
    bool convert_video(const AVStream& stream) {
        if(!init_video(stream)) return false;
        return av_bsf_send_packet(annex_b,packet)==0&&av_bsf_receive_packet(annex_b,packet)==0;
    }
};

struct AdtsFormat { int sample_rate; int channels; };
bool compatible_audio(AVCodecID id, bool mp4) {
    return id==AV_CODEC_ID_AAC||id==AV_CODEC_ID_MP3||id==AV_CODEC_ID_AC3||id==AV_CODEC_ID_EAC3||
        (mp4 && (id==AV_CODEC_ID_FLAC||id==AV_CODEC_ID_ALAC||id==AV_CODEC_ID_OPUS));
}

bool mp4_audio_config(const AVCodecParameters& codec) {
    switch(codec.codec_id) {
    case AV_CODEC_ID_AAC: {
        if(codec.codec_tag!=MKTAG('m','p','4','a') || !codec.extradata ||
           codec.extradata_size<2 || codec.extradata_size>64) return false;
        const unsigned object_type=codec.extradata[0]>>3;
        // AOT 2 may still signal SBR or PS in the extension or implicitly in-band.
        // FFmpeg interprets the full AudioSpecificConfig and owns AAC decoding.
        return object_type==2 || object_type==5 || object_type==29;
    }
    case AV_CODEC_ID_AC3: return codec.codec_tag==MKTAG('a','c','-','3');
    case AV_CODEC_ID_EAC3: return codec.codec_tag==MKTAG('e','c','-','3');
    case AV_CODEC_ID_FLAC: return codec.codec_tag==MKTAG('f','L','a','C');
    case AV_CODEC_ID_ALAC:
        // The cookie describes the allocation before libavcodec sees a packet.
        return codec.codec_tag==MKTAG('a','l','a','c') && codec.extradata && codec.extradata_size>=36 &&
            AV_RB32(codec.extradata+12)>0 && AV_RB32(codec.extradata+12)<=HlsAudioDecoder::max_frame_samples;
    case AV_CODEC_ID_OPUS: return codec.codec_tag==MKTAG('O','p','u','s');
    default: return true;
    }
}
constexpr int aac_rates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000,
                             22050, 16000, 12000, 11025, 8000, 7350};

AdtsFormat adts_aac_lc(const AVPacket& packet) {
    if (packet.size < 7) return {};
    const auto* data = packet.data;
    const unsigned rate = (data[2] >> 2) & 15;
    const unsigned channels = ((data[2] & 1) << 2) | (data[3] >> 6);
    const int frame_bytes = ((data[3] & 3) << 11) | (data[4] << 3) | (data[5] >> 5);
    // The AAC decoder reports the actual input format to swresample. BipBop
    // uses index 7 (22.05 kHz), and all standard ADTS rates can be resampled.
    if (data[0] != 0xff || (data[1] & 0xf6) != 0xf0 || (data[2] >> 6) != 1 ||
        rate >= sizeof(aac_rates) / sizeof(*aac_rates) || (channels != 1 && channels != 2) ||
        ((data[1] & 1) == 0 && packet.size < 9) ||
        (data[6] & 3) || frame_bytes != packet.size) return {};
    return {aac_rates[rate], int(channels)};
}

// Validate the two resources independently before exposing their virtual
// concatenation to MOV. Only self-contained, movie-relative fragments fit it.
struct Box { uint32_t type=0; const uint8_t* data=nullptr; size_t size=0; };
constexpr uint32_t fourcc(char a,char b,char c,char d) { return MKBETAG(a,b,c,d); }
bool read_box(const uint8_t*& cursor, size_t& remaining, Box& box) {
    if (remaining<8) return false;
    uint64_t size=AV_RB32(cursor);
    const size_t header=size==1?16:8;
    if (remaining<header) return false;
    if (size==1) size=AV_RB64(cursor+8);
    if (size<header||size>remaining) return false;
    box.type=AV_RB32(cursor+4);box.data=cursor+header;box.size=size_t(size)-header;
    cursor+=size_t(size);remaining-=size_t(size);
    return true;
}
bool encryption_box(uint32_t type) {
    return type==fourcc('p','s','s','h')||type==fourcc('s','e','n','c')||type==fourcc('s','a','i','z')||
        type==fourcc('s','a','i','o')||type==fourcc('t','e','n','c')||type==fourcc('s','i','n','f')||
        type==fourcc('e','n','c','v')||type==fourcc('e','n','c','a');
}

DirectError inspect_boxes(const uint8_t* at, size_t length, unsigned depth, bool& mvex,
                          bool sample_descriptions = false, unsigned* video_entries = nullptr) {
    if (depth>8) return DirectError::Mp4Boxes;
    Box child;
    while (length) {
        if (!read_box(at,length,child)) return DirectError::Mp4Boxes;
        if (encryption_box(child.type)) return DirectError::EncryptedMedia;
        size_t skip=0;
        switch (child.type) {
        case fourcc('m','v','e','x'): mvex=true; break;
        case fourcc('t','r','a','k'): case fourcc('m','d','i','a'): case fourcc('m','i','n','f'):
        case fourcc('s','t','b','l'): break;
        case fourcc('s','t','s','d'): skip=8; break;  // full box and entry count
        case fourcc('d','v','c','C'): case fourcc('d','v','v','C'): case fourcc('d','v','w','C'):
        case fourcc('d','v','h','1'): case fourcc('d','v','h','e'):
        case fourcc('m','d','c','v'): case fourcc('c','l','l','i'): return DirectError::HevcHdr;
        case fourcc('a','v','0','1'):
        case fourcc('a','v','c','1'): case fourcc('a','v','c','3'):
        case fourcc('h','v','c','1'): case fourcc('h','e','v','1'):
            if(sample_descriptions && video_entries)
                *video_entries|=child.type==fourcc('a','v','0','1')?1u:2u;
            skip=78;
            break;
        case fourcc('m','p','4','a'): case fourcc('f','L','a','C'):
        case fourcc('a','l','a','c'): case fourcc('O','p','u','s'):
            // The ALAC sample entry and its codec-specific child both use alac.
            if (!sample_descriptions) continue;
            if (child.size<28 || AV_RB16(child.data+8)!=0) return DirectError::Mp4Config;
            skip=28;
            break;
        default: continue;
        }
        if (child.size<skip) return DirectError::Mp4Boxes;
        const auto error=inspect_boxes(child.data+skip,child.size-skip,depth+1,mvex,
                                       child.type==fourcc('s','t','s','d'),video_entries);
        if (error!=DirectError::None) return error;
    }
    return DirectError::None;
}

struct Mp4SampleTime {
    int64_t dts, composition;
    uint32_t duration;
};
using Mp4Times = std::map<uint32_t,std::vector<Mp4SampleTime>>;
using Mp4Defaults = std::map<uint32_t,uint32_t>;

DirectError inspect_fragment(const Box& moof, uint32_t& sequence, const Mp4Defaults& defaults,
                             Mp4Times& clocks, unsigned& total_samples) {
    auto* at=moof.data;
    auto remaining=moof.size;
    Box child;
    unsigned tracks=0;
    bool sequence_seen=false, implicit_base=false;
    while (remaining) {
        if (!read_box(at,remaining,child)) return DirectError::Mp4Boxes;
        if (encryption_box(child.type)) return DirectError::EncryptedMedia;
        if (child.type==fourcc('m','f','h','d')) {
            if (sequence_seen||child.size!=8||AV_RB32(child.data)!=0) return DirectError::Mp4Boxes;
            sequence_seen=true;sequence=AV_RB32(child.data+4);
        }
        if (child.type!=fourcc('t','r','a','f')) continue;
        if (++tracks>2) return DirectError::Mp4Track;
        auto* field=child.data;
        auto left=child.size;
        bool tfhd=false,tfdt=false;
        uint32_t track=0, default_duration=0;
        uint64_t decode_time=0;
        std::vector<Box> runs;
        Box entry;
        while (left) {
            if (!read_box(field,left,entry)) return DirectError::Mp4Boxes;
            if (encryption_box(entry.type)) return DirectError::EncryptedMedia;
            if (entry.type==fourcc('t','f','h','d')) {
                if(tfhd||entry.size<8||entry.data[0]) return DirectError::Mp4Boxes;
                const uint32_t flags=AV_RB32(entry.data);
                if(flags & ~0x03003au) return DirectError::Mp4Boxes;
                const size_t duration_at=8+((flags&2)?4:0);
                const size_t size=duration_at+((flags&8)?4:0)+((flags&16)?4:0)+((flags&32)?4:0);
                if(entry.size!=size) return DirectError::Mp4Boxes;
                track=AV_RB32(entry.data+4);
                if(!track) return DirectError::Mp4Boxes;
                const auto def=defaults.find(track);
                default_duration=flags&8?AV_RB32(entry.data+duration_at):def==defaults.end()?0:def->second;
                tfhd=true;
                implicit_base|=(flags&0x020000)==0;
            } else if (entry.type==fourcc('t','f','d','t')) {
                if(tfdt||entry.size<8||entry.data[0]>1||entry.size!=(entry.data[0]?12u:8u))
                    return DirectError::Mp4Boxes;
                decode_time=entry.data[0]?AV_RB64(entry.data+4):AV_RB32(entry.data+4);
                tfdt=true;
            } else if (entry.type==fourcc('t','r','u','n')) {
                if(entry.size<8||entry.data[0]>1||runs.size()>=max_segment_packets)
                    return DirectError::Mp4Boxes;
                runs.push_back(entry);
            }
        }
        if(!tfhd||!tfdt||runs.empty()||decode_time>uint64_t(INT64_MAX)) return DirectError::Mp4Boxes;
        auto& timeline=clocks[track];
        if(clocks.size()>2) return DirectError::Mp4Track;
        for(const auto& run:runs) {
            const auto flags=AV_RB32(run.data)&0xffffff;
            const auto count=AV_RB32(run.data+4);
            if((flags&~0xf05u)||(&run==&runs.front()&&!(flags&1))||
               count>max_segment_packets-total_samples) return DirectError::Mp4Boxes;
            const size_t header=8+((flags&1)?4:0)+((flags&4)?4:0);
            const size_t words=unsigned(bool(flags&0x100))+unsigned(bool(flags&0x200))+
                unsigned(bool(flags&0x400))+unsigned(bool(flags&0x800));
            if(run.size!=header+count*4*words) return DirectError::Mp4Boxes;
            const uint8_t* sample=run.data+header;
            for(unsigned i=0;i<count;++i,sample+=4*words) {
                const uint32_t duration=flags&0x100?AV_RB32(sample):default_duration;
                const uint32_t offset=flags&0x800?AV_RB32(sample+4*(words-1)):0;
                const int64_t composition=run.data[0] && (offset&0x80000000u)?
                    int64_t(offset)-0x100000000LL:offset;
                if(decode_time>uint64_t(INT64_MAX)-duration) return DirectError::Mp4Boxes;
                timeline.push_back({int64_t(decode_time),composition,duration});
                decode_time+=duration;
            }
            total_samples+=count;
        }
    }
    return tracks&&sequence_seen&&(!implicit_base||tracks==1)?DirectError::None:DirectError::Mp4Boxes;
}

DirectError inspect_mp4(const std::string& init, const std::string& fragment, unsigned& fragments,
                        Mp4Times& clocks) {
    const auto* at=reinterpret_cast<const uint8_t*>(init.data());
    size_t remaining=init.size();
    Box box;
    bool ftyp=false,moov=false,mvex=false;
    Mp4Defaults defaults;
    while(remaining) {
        if(!read_box(at,remaining,box)) return DirectError::Mp4Boxes;
        if(encryption_box(box.type)) return DirectError::EncryptedMedia;
        if(box.type==fourcc('f','t','y','p')) {
            if(ftyp||moov||box.size<8) return DirectError::Mp4Boxes;
            ftyp=true;
        } else if(box.type==fourcc('m','o','o','v')) {
            if(!ftyp||moov) return DirectError::Mp4Boxes;
            moov=true;
            const auto error=inspect_boxes(box.data,box.size,0,mvex);
            if(error!=DirectError::None) return error;
            const auto* field=box.data;
            auto left=box.size;
            Box child;
            while(left) {
                if(!read_box(field,left,child)) return DirectError::Mp4Boxes;
                if(child.type!=fourcc('m','v','e','x')) continue;
                const auto* nested=child.data;
                auto bytes=child.size;
                Box entry;
                while(bytes) {
                    if(!read_box(nested,bytes,entry)) return DirectError::Mp4Boxes;
                    if(entry.type!=fourcc('t','r','e','x')) continue;
                    if(entry.size!=24||AV_RB32(entry.data)||defaults.size()>=8||
                       !defaults.emplace(AV_RB32(entry.data+4),AV_RB32(entry.data+12)).second)
                        return DirectError::Mp4Boxes;
                }
            }
        } else if(box.type!=fourcc('f','r','e','e')&&box.type!=fourcc('s','k','i','p')) return DirectError::Mp4Boxes;
    }
    if(!ftyp||!moov||!mvex) return DirectError::Mp4Boxes;
    at=reinterpret_cast<const uint8_t*>(fragment.data());remaining=fragment.size();
    bool awaiting_data=false;
    uint32_t previous_sequence=0;
    unsigned total_samples=0;
    while(remaining) {
        if(!read_box(at,remaining,box)) return DirectError::Mp4Boxes;
        if(encryption_box(box.type)) return DirectError::EncryptedMedia;
        if(box.type==fourcc('m','o','o','f')) {
            if(awaiting_data||fragments>=128) return DirectError::Mp4Boxes;
            uint32_t sequence=0;
            const auto error=inspect_fragment(box,sequence,defaults,clocks,total_samples);
            if(error!=DirectError::None) return error;
            if(fragments&&sequence<=previous_sequence) return DirectError::Mp4Boxes;
            previous_sequence=sequence;
            awaiting_data=true;
        } else if(box.type==fourcc('m','d','a','t')) {
            if(!awaiting_data||!box.size) return DirectError::Mp4Boxes;
            awaiting_data=false;
            ++fragments;
        } else if(box.type!=fourcc('s','t','y','p')&&box.type!=fourcc('s','i','d','x')&&
                  box.type!=fourcc('e','m','s','g')&&box.type!=fourcc('p','r','f','t')&&
                  box.type!=fourcc('f','r','e','e')&&box.type!=fourcc('s','k','i','p')&&
                  box.type!=fourcc('m','f','r','a')) return DirectError::Mp4Boxes;
    }
    return fragments&&!awaiting_data?DirectError::None:DirectError::Mp4Boxes;
}

bool prefer_variant(double candidate, double selected) {
    // Prefer rates that fit a maximum-length segment in the download budget.
    // Keep a higher-rate rendition eligible when the master offers no smaller one.
    constexpr double budget = double(max_segment_bytes) * 8 / 12;
    if (candidate <= 0) return false;
    if (selected <= 0) return true;
    if (candidate <= budget) return selected > budget || candidate > selected;
    return selected > budget && candidate < selected;
}
} // namespace

void direct_hls_log_setup() { av_log_set_callback(hls_ffmpeg_log); }

bool direct_mp4_init_is_av1(const std::string& init) {
    const auto* at=reinterpret_cast<const uint8_t*>(init.data());
    auto length=init.size();
    unsigned entries=0;
    bool mvex=false,seen_moov=false;
    Box box;
    while(length) {
        if(!read_box(at,length,box)||encryption_box(box.type)) return false;
        if(box.type==fourcc('m','o','o','v')) {
            if(seen_moov||inspect_boxes(box.data,box.size,0,mvex,false,&entries)!=DirectError::None)
                return false;
            seen_moov=true;
        }
    }
    return mvex && entries==1;
}

DirectError direct_parse_playlist(const std::string& text, const std::string& base, DirectPlaylist& playlist,
                                 bool authenticated_child) {
    playlist = DirectPlaylist();
    const auto limit=direct_playlist_limit(base,authenticated_child);
    if (text.size() > limit) {
        fprintf(stderr,"[hls-limit] reason=manifest-bytes actual=%zu max=%zu\n",text.size(),limit);
        return DirectError::StreamLimit;
    }
    if (text.find('\0') != std::string::npos || text.find("{$") != std::string::npos) return DirectError::PlaylistSyntax;
    std::istringstream lines(text);
    std::string line;
    if (!std::getline(lines, line) || (line != "#EXTM3U" && line != "#EXTM3U\r")) return DirectError::PlaylistSyntax;
    bool master = false, end = false, waiting_variant = false;
    struct Variant { std::string url, audio; VariantCapability capability; unsigned index; };
    std::vector<Variant> candidates;
    std::map<std::string,bool> audio_groups;
    struct ExternalAudio { std::string uri; bool preferred=false; };
    std::map<std::string,ExternalAudio> external_groups;
    const bool https_split=starts(base,"https://");
    const bool split_probe=direct_mlhls_uri(base)||https_split;
    std::string variant_audio;
    VariantCapability capability;
    int64_t duration = 0;
    unsigned variants = 0;
    bool unsupported_video = false;
    unsigned init=0, period=0;
    HlsRange next_range;
    std::string yt_base, yt_prefix;
    std::vector<std::string> yt_params;
    unsigned yt_expanded=0;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        // SESSION-DATA is descriptive master-playlist metadata. Do not
        // interpret its VALUE or fetch its URI. The total manifest cap stays.
        if (starts(line,"#EXT-X-SESSION-DATA:") && !waiting_variant &&
            !duration && !end && !init && !period && !next_range.length &&
            playlist.segments.empty()) {
            if (line.size() > 8192)
                fprintf(stderr,"[hls-metadata] tag=SESSION-DATA bytes=%zu action=ignored\n",line.size());
            continue;
        }
        if (line.size() > 8192) {
            const auto tag=line[0]=='#'?line.substr(0,line.find(':')):std::string();
            const bool safe_tag=!tag.empty() && tag.size()<=48 &&
                tag.find_first_not_of("#-ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789")==std::string::npos;
            playlist.diagnostic_tag=safe_tag?tag:"line-limit";
            fprintf(stderr,"[hls-limit] reason=line-bytes tag=%s actual=%zu max=8192\n",
                    playlist.diagnostic_tag.c_str(),line.size());
            return DirectError::StreamLimit;
        }
        if (line[0] != '#') {
            if (end || (master && !waiting_variant) || (!master && duration == 0)) return DirectError::PlaylistSyntax;
            const bool condensed=!yt_base.empty() && !master && starts(line,yt_prefix.c_str());
            const auto url=condensed?expand_yt_segment(yt_base,yt_prefix,yt_params,line):HlsRelay::resolve(base,line);
            if(condensed) {
                if(url.empty()) {
                    fprintf(stderr,"[yt-condensed] stage=expand result=invalid\n");
                    return DirectError::PlaylistSyntax;
                }
                ++yt_expanded;
            }
            if(!master && direct_mlhls_uri(url)) {
                fprintf(stderr,"[yt-condensed] stage=segment-uri result=virtual-unresolved tag=%d\n",int(!yt_base.empty()));
                return DirectError::PlaylistSyntax;
            }
            if (url.empty()) return DirectError::PlaylistSyntax;
            if (master) {
                candidates.push_back({url,variant_audio,capability,variants});
                waiting_variant = false;
            } else {
                if (playlist.segments.size() >= 4096 || playlist.duration_ns > 24 * 60 * 60 * second - duration) {
                    playlist.diagnostic_tag="segment-limit";
                    fprintf(stderr,"[hls-limit] reason=segment-count-or-duration segments=%zu duration-ms=%lld\n",
                            playlist.segments.size(),(long long)(playlist.duration_ns/1000000));
                    return DirectError::StreamLimit;
                }
                if (period&&!init) return DirectError::PlaylistDiscontinuity;
                if (!resolve_range(next_range,url,playlist.segments)) return DirectError::PlaylistByteRange;
                DirectSegment segment;
                segment.url=url;segment.start_ns=playlist.duration_ns;segment.duration_ns=duration;
                segment.range=next_range;segment.init=init;segment.period=period;
                playlist.segments.push_back(std::move(segment));
                next_range={};
                playlist.duration_ns += duration;
                duration = 0;
            }
        } else if (starts(line,"#YT-EXT-CONDENSED-URL:") || starts(line,"#YT-EXT-CONDENSED-URI:")) {
            if(!direct_mlhls_uri(base) || master || end || duration || !playlist.segments.empty() || !yt_base.empty())
                return DirectError::PlaylistSyntax;
            yt_base=attribute(line,"BASE-URI");
            yt_prefix=attribute(line,"PREFIX");
            const auto raw=attribute(line,"PARAMS");
            if(yt_base.compare(0,8,"https://")!=0 || !direct_uri_valid(yt_base) || yt_base.find('?')!=std::string::npos ||
               yt_prefix.empty() || yt_prefix.size()>64 || yt_prefix.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-/")!=std::string::npos ||
               raw.empty() || raw.size()>1024) return DirectError::PlaylistSyntax;
            for(size_t pos=0;;) {
                const auto comma=raw.find(',',pos);
                const auto param=raw.substr(pos,comma-pos);
                if(param.empty() || param.size()>64 || yt_params.size()>=32 ||
                   param.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")!=std::string::npos)
                    return DirectError::PlaylistSyntax;
                yt_params.push_back(param);
                if(comma==std::string::npos) break;
                pos=comma+1;
            }
            fprintf(stderr,"[yt-condensed] stage=header params=%zu prefix-bytes=%zu\n",yt_params.size(),yt_prefix.size());
        } else if (starts(line, "#EXT-X-STREAM-INF:")) {
            if (end || duration || waiting_variant || init || period || next_range.length || !playlist.segments.empty()) return DirectError::PlaylistSyntax;
            if (++variants > 256) {
                playlist.diagnostic_tag="#EXT-X-STREAM-INF";
                fprintf(stderr,"[hls-limit] reason=variant-count actual=%u max=256\n",variants);
                return DirectError::StreamLimit;
            }
            master = waiting_variant = true;
            capability=b7_variant_capability(line);
            unsupported_video |= capability.rejection &&
                (!strcmp(capability.rejection,"unsupported-video-codec")||
                 !strcmp(capability.rejection,"unsupported-hevc-profile")||
                 !strcmp(capability.rejection,"unsupported-avc-profile"));
            variant_audio=attribute(line,"AUDIO");
        } else if (starts(line,"#EXT-X-MEDIA:")) {
            if (attribute(line,"TYPE")=="AUDIO") {
                const auto group=attribute(line,"GROUP-ID");
                if (group.empty()||group.size()>128||audio_groups.size()>=64) return DirectError::PlaylistSyntax;
                const auto raw=attribute(line,"URI");
                audio_groups[group] |= raw.empty();
                if(split_probe && !raw.empty()) {
                    const auto resolved=HlsRelay::resolve(base,raw);
                    if(!resolved.empty()) {
                        const bool preferred=attribute(line,"DEFAULT")=="YES";
                        auto& choice=external_groups[group];
                        if(choice.uri.empty() || (preferred && !choice.preferred)) {
                            choice.uri=resolved;choice.preferred=preferred;
                        }
                    }
                }
            }
        } else if (starts(line,"#EXT-X-MAP:")) {
            if (master||end) return DirectError::PlaylistSyntax;
            DirectInitSegment map;
            playlist.diagnostic_tag="#EXT-X-MAP";
            if (!map_attributes(line,map.url,map.range)) return DirectError::PlaylistSyntax;
            map.url=HlsRelay::resolve(base,map.url);
            if (map.url.empty()) return DirectError::PlaylistSyntax;
            if (map.range.length && (map.range.offset == UINT64_MAX || map.range.length > 1024 * 1024 ||
                                     map.range.offset > uint64_t(INT64_MAX) - map.range.length))
                return DirectError::PlaylistByteRange;
            const auto prior=std::find_if(playlist.maps.begin(),playlist.maps.end(),[&](const DirectInitSegment& other){
                return map.url==other.url&&map.range==other.range;
            });
            if (prior==playlist.maps.end()) {
                if (playlist.maps.size()>=64) {
                    fprintf(stderr,"[hls-limit] reason=map-count actual=%zu max=64\n",playlist.maps.size()+1);
                    return DirectError::StreamLimit;
                }
                playlist.maps.push_back(std::move(map));init=unsigned(playlist.maps.size());
            } else init=unsigned(prior-playlist.maps.begin()+1);
        } else if (starts(line,"#EXT-X-BYTERANGE:")) {
            if (master||end||next_range.length||!parse_range(line.substr(sizeof("#EXT-X-BYTERANGE:")-1),next_range))
                return DirectError::PlaylistByteRange;
        } else if (line=="#EXT-X-DISCONTINUITY") {
            if (master||end||period>=64) return DirectError::PlaylistDiscontinuity;
            playlist.diagnostic_tag=line;
            ++period;
        } else if (starts(line, "#EXTINF:")) {
            double parsed = 0;
            if (master || end || duration || !decimal(line.substr(8, line.find(',') - 8), parsed) || parsed < 0.01)
                return DirectError::PlaylistSyntax;
            if (parsed > 12) {
                playlist.diagnostic_tag="#EXTINF";
                fprintf(stderr,"[hls-limit] reason=segment-duration actual=%.3f max=12\n",parsed);
                return DirectError::StreamLimit;
            }
            duration = int64_t(std::llround(parsed * second));
        } else if (line == "#EXT-X-ENDLIST") {
            if (master || duration || end) return DirectError::PlaylistSyntax;
            end = true;
        } else if (!starts(line, "#EXT") || line == "#EXT-X-INDEPENDENT-SEGMENTS" ||
                   line == "#EXT-X-KEY:METHOD=NONE" || starts(line, "#EXT-X-VERSION:") ||
                   starts(line, "#EXT-X-TARGETDURATION:") || starts(line, "#EXT-X-MEDIA-SEQUENCE:") ||
                   starts(line, "#EXT-X-PLAYLIST-TYPE:") || starts(line, "#EXT-X-PROGRAM-DATE-TIME:") ||
                   starts(line, "#EXT-X-I-FRAME-STREAM-INF:")) {
            continue;
        } else {
            if (!starts(line, "#EXT-X-")) continue; // HLS clients ignore other extended comments.
            const auto tag = line.substr(0, line.find(':'));
            if (tag.size() > 48 || tag.find_first_not_of("#-ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") != std::string::npos)
                return DirectError::PlaylistSyntax;
            if (tag == "#EXT-X-KEY" || tag == "#EXT-X-SESSION-KEY") {
                playlist.diagnostic_tag = tag; return DirectError::PlaylistEncryption;
            }
            if (tag == "#EXT-X-I-FRAMES-ONLY") {
                playlist.diagnostic_tag = tag; return DirectError::PlaylistInitSegment;
            }
            if (tag == "#EXT-X-BYTERANGE") {
                playlist.diagnostic_tag = tag; return DirectError::PlaylistByteRange;
            }
            if (tag == "#EXT-X-GAP" || tag == "#EXT-X-PART" || tag == "#EXT-X-SKIP" ||
                tag == "#EXT-X-PRELOAD-HINT" || tag == "#EXT-X-CONTENT-STEERING" || tag == "#EXT-X-DEFINE") {
                playlist.diagnostic_tag = tag; return DirectError::PlaylistTag;
            }
            // Unknown tags and metadata such as DATERANGE do not change
            // where this single-rendition VOD reader gets its complete segments.
            if (playlist.diagnostic_tag.empty()) playlist.diagnostic_tag = tag;
        }
    }
    if (waiting_variant || duration || next_range.length) return DirectError::PlaylistSyntax;
    if (master) {
        bool external_audio=false;
        candidates.erase(std::remove_if(candidates.begin(),candidates.end(),[&](const Variant& variant) {
            const char* reason=variant.capability.rejection;
            if(!reason && !variant.audio.empty()) {
                const auto group=audio_groups.find(variant.audio);
                if(group==audio_groups.end()||!group->second) {
                    external_audio=true;
                    const auto external=external_groups.find(variant.audio);
                    const bool avc=!strcmp(variant.capability.codec,"h264");
                    const bool hevc_hd=https_split &&
                        !strcmp(variant.capability.codec,"hevc") &&
                        variant.capability.width>0 &&
                        variant.capability.height>0 &&
                        variant.capability.width<=1920 &&
                        variant.capability.height<=1080;
                    if(split_probe && (avc||hevc_hd) &&
                       external!=external_groups.end() &&
                       !external->second.uri.empty() &&
                       (!https_split ||
                        (starts(variant.url,"https://") &&
                         starts(external->second.uri,"https://")))) {
                        playlist.separate_audio[variant.url]=external->second.uri;
                        fprintf(stderr,"[direct-hls] stage=split-probe ordinal=%u codec=%s mode=split\n",variant.index,variant.capability.codec);
                    } else reason="separate-audio";
                }
            }
            if(reason) fprintf(stderr,"[direct-hls] stage=variant-declaration ordinal=%u codec=%s result=%s\n",
                              variant.index,variant.capability.codec,reason);
            return reason!=nullptr;
        }),candidates.end());
        std::stable_sort(candidates.begin(),candidates.end(),[](const Variant& left,const Variant& right) {
            const auto& a=left.capability;
            const auto& b=right.capability;
            if(a.confidence!=b.confidence) return a.confidence>b.confidence;
            constexpr double budget=double(max_segment_bytes)*8/12;
            if((a.peak<=budget)!=(b.peak<=budget)) return a.peak<=budget;
            if(a.width*a.height!=b.width*b.height) return a.width*a.height>b.width*b.height;
            if(a.fps!=b.fps) return a.fps>b.fps;
            if(!strcmp(a.codec,"h264") && !strcmp(b.codec,"hevc")) return true;
            if(!strcmp(a.codec,"hevc") && !strcmp(b.codec,"h264")) return false;
            return prefer_variant(a.average,b.average);
        });
        for (auto& variant : candidates) {
            if(std::find(playlist.variants.begin(),playlist.variants.end(),variant.url)==playlist.variants.end()) {
                const auto& c=variant.capability;
                fprintf(stderr,"[direct-hls] stage=variant-ranked rank=%zu ordinal=%u codec=%s geometry=%dx%d fps=%.3f "
                        "peak=%.0f average=%.0f\n",playlist.variants.size()+1,variant.index,c.codec,c.width,c.height,
                        c.fps,c.peak,c.average);
                playlist.variants.push_back(std::move(variant.url));
            }
        }
        if(!playlist.variants.empty()) return DirectError::None;
        if(split_probe && external_audio) return DirectError::SeparateAudio;
        if(unsupported_video) return DirectError::VideoCodec;
        return external_audio?DirectError::SeparateAudio:DirectError::PlaylistVariant;
    }
    if(yt_expanded) fprintf(stderr,"[yt-condensed] stage=expanded segments=%u\n",yt_expanded);
    if (playlist.segments.empty()) return period?DirectError::PlaylistDiscontinuity:DirectError::PlaylistSyntax;
    return end ? DirectError::None : DirectError::PlaylistLive;
}

// Packed Audio HLS (RFC 8216): ID3 PRIV transport timestamp + ADTS AAC.
// This helper accepts clear AAC-LC only and never opens a URL or reads a key.
static DirectError demux_packed_aac(const std::string& data,
        const std::atomic<bool>& cancelled,AudioDecoder& aac,
        int64_t video_anchor,DirectDemuxedSegment& out) {
    const auto* p=reinterpret_cast<const uint8_t*>(data.data());
    const size_t n=data.size();
    size_t off=0;
    bool stamped=false;
    uint64_t ticks=0;
    const auto syncsafe=[](const uint8_t* b,uint32_t& v) {
        if((b[0]|b[1]|b[2]|b[3])&0x80) return false;
        v=(uint32_t(b[0])<<21)|(uint32_t(b[1])<<14)|(uint32_t(b[2])<<7)|b[3];
        return true;
    };
    while(n-off>=3 && !memcmp(p+off,"ID3",3)) {
        if(cancelled) return DirectError::FetchCancelled;
        if(n-off<10) return DirectError::SegmentContainer;
        const auto* tag=p+off;
        uint32_t size=0;
        // Reject unsupported unsynchronization, extended headers and footers.
        if((tag[3]!=3 && tag[3]!=4)||tag[5]||!syncsafe(tag+6,size)||
           size>65536||size>n-off-10) return DirectError::SegmentContainer;
        size_t pos=10, end=10+size;
        while(end-pos>=10 && tag[pos]) {
            const auto* frame=tag+pos;
            uint32_t len=0;
            if(tag[3]==4) { if(!syncsafe(frame+4,len)) return DirectError::SegmentContainer; }
            else len=AV_RB32(frame+4);
            if(len>end-pos-10) return DirectError::SegmentContainer;
            if(!memcmp(frame,"PRIV",4) && !frame[8] && !frame[9]) {
                static const char owner[]="com.apple.streaming.transportStreamTimestamp";
                const auto* body=frame+10;
                if(len==sizeof(owner)+8 && !memcmp(body,owner,sizeof(owner))) {
                    const uint64_t value=AV_RB64(body+sizeof(owner));
                    if(value>>33 || (stamped && ticks!=value)) return DirectError::AudioTimestamp;
                    ticks=value;stamped=true;
                }
            }
            pos+=10+len;
        }
        off+=10+size;
    }
    if(n-off<7 || p[off]!=0xff || (p[off+1]&0xf6)!=0xf0) {
        const char* shape=n>=8&&!memcmp(p+4,"ftyp",4)?"iso-bmff":
            n>=8&&!memcmp(p+4,"moof",4)?"fmp4":
            n>=4&&!memcmp(p,"OggS",4)?"ogg":
            n>=4&&!memcmp(p,"RIFF",4)?"riff":
            n>=3&&!memcmp(p,"ID3",3)?"id3-non-adts":"unknown";
        fprintf(stderr,"[packed-aac] stage=probe shape=%s bytes=%zu\n",shape,n);
        return DirectError::SegmentContainer;
    }
    out.container="packed-aac";
    out.audio_codec=AV_CODEC_ID_AAC;out.audio_codec_name="aac";
    // Prefer the sender's 33-bit MPEG clock; unwrap near the video timeline.
    // A raw ADTS segment has no timestamps. Its first sample is provisionally
    // anchored to the corresponding video segment's first presentation time.
    int64_t anchor=video_anchor;
    if(stamped) {
        constexpr int64_t wrap=INT64_C(1)<<33;
        const int64_t near=av_rescale_q(video_anchor,AVRational{1,int(second)},AVRational{1,90000});
        int64_t candidate=int64_t(ticks)+(near/wrap)*wrap;
        if(candidate-near>wrap/2) candidate-=wrap;
        if(near-candidate>wrap/2) candidate+=wrap;
        anchor=av_rescale_q(candidate,AVRational{1,90000},AVRational{1,int(second)});
    }
    fprintf(stderr,"[packed-aac] stage=clock source=%s delta-ns=%lld\n",
            stamped?"id3-priv":"video-segment-anchor",(long long)(anchor-video_anchor));
    if(anchor< -second || anchor>2*24*60*60*second ||
       std::abs(anchor-video_anchor)>500000000) return DirectError::AudioTimestamp;
    int64_t samples=0;
    while(off<n) {
        if(cancelled) return DirectError::FetchCancelled;
        if(n-off<7 || ++out.audio_input_packets>max_segment_packets) return DirectError::AudioCodec;
        const auto* h=p+off;
        const size_t len=((size_t(h[3])&3)<<11)|(size_t(h[4])<<3)|(h[5]>>5);
        if(len<7 || len>n-off) return DirectError::AudioCodec;
        AVPacket packet={};packet.data=const_cast<uint8_t*>(h);packet.size=int(len);
        const auto cfg=adts_aac_lc(packet);
        if(!cfg.sample_rate || (out.aac_sample_rate &&
           (out.aac_sample_rate!=cfg.sample_rate || out.aac_channels!=cfg.channels)))
            return DirectError::AudioCodec;
        out.aac_sample_rate=cfg.sample_rate;out.aac_channels=cfg.channels;
        DirectAccessUnit unit;
        if(!aac.decode_adts(h,len,unit.data)) return DirectError::AudioCodec;
        off+=len;++out.audio_decoded_packets;
        if(unit.data.empty()) {
            if(++out.aac_without_pcm>8) return DirectError::AudioCodec;
            continue;
        }
        if(unit.data.size()%4 || unit.data.size()>max_segment_bytes-out.bytes)
            return DirectError::StreamLimit;
        const auto scale=[](int64_t count){return av_rescale_q(count,AVRational{1,44100},AVRational{1,int(second)});};
        unit.pts_ns=unit.dts_ns=anchor+scale(samples);
        const auto count=int64_t(unit.data.size()/4);
        unit.duration_ns=scale(samples+count)-scale(samples);
        samples+=count;
        if(samples>13*44100 || unit.duration_ns<=0 || unit.duration_ns>second) return DirectError::StreamLimit;
        if(!out.audio_packets++) out.first_pcm_bytes=unit.data.size();
        out.bytes+=unit.data.size();out.packets.push_back(std::move(unit));
    }
    if(!out.audio_packets) return DirectError::AudioCodec;
    out.audio_frames=out.audio_packets;
    fprintf(stderr,"[packed-aac] stage=decoded rate=%d channels=%d frames=%u pcm-samples=%lld\n",
            out.aac_sample_rate,out.aac_channels,out.audio_packets,(long long)samples);
    return DirectError::None;
}

DirectError direct_demux_segment(const std::string& data,const std::string& init,const std::atomic<bool>& cancelled,
                               AudioDecoder& aac,HlsAudioDecoder& audio,int width,int height,
                               bool mute,bool drain,bool continuing_init,DirectDemuxedSegment& segment,bool audio_only,int64_t audio_anchor_ns,bool pes_video) {
    segment = DirectDemuxedSegment();
    const TimestampWarnings warnings(segment.ffmpeg_timestamp_warnings);
    if (cancelled) return DirectError::FetchCancelled;
    if (data.size() > max_segment_bytes) return DirectError::StreamLimit;
    const bool mp4=!init.empty();
    if(audio_only && mute) return DirectError::SeparateAudio;
    Mp4Times clocks;
    if (mp4) {
        segment.container="fmp4";
        if (init.size()>1024*1024) return DirectError::StreamLimit;
        const auto result=inspect_mp4(init,data,segment.fragments,clocks);
        if(result!=DirectError::None) return result;
    } else {
        // Match MPEG-TS even with a misleading suffix or MIME type.
        const auto probe_size = std::min(data.size(), size_t(64 * 1024));
        std::vector<uint8_t> prefix(probe_size + AVPROBE_PADDING_SIZE, 0);
        std::copy_n(data.begin(), probe_size, prefix.begin());
        AVProbeData probe = {};
        probe.filename = "";
        probe.buf = prefix.data();
        probe.buf_size = int(probe_size);
        const auto* input = av_probe_input_format3(&probe, 1, &segment.probe_score);
        if (!input || std::strcmp(input->name, "mpegts")) {
            if(audio_only) return demux_packed_aac(data,cancelled,aac,audio_anchor_ns,segment);
            if (data.size() >= 8 && (!data.compare(4, 4, "styp") || !data.compare(4, 4, "moof") ||
                                   !data.compare(4, 4, "sidx"))) {
                segment.container = "fmp4";
                return DirectError::PlaylistInitSegment;
            }
            if (data.size() >= 8 && !data.compare(4, 4, "ftyp")) segment.container = "iso-bmff";
            return DirectError::SegmentContainer;
        }
        segment.container = "mpegts";
    }
    SegmentReader reader(init, data, cancelled);
    Demuxer demux;
    HevcStream hevc;
    bool discard_hevc_rasl=false;
    const AVStream* decoded_stream=nullptr;
    if(mute) segment.audio_fallback="audio-disabled";
    if (pes_video && (mp4 || !mute || audio_only)) return DirectError::SegmentContainer;
    if (!demux.open(reader,mp4,pes_video)) return cancelled ? DirectError::FetchCancelled : DirectError::DemuxOpen;
    if (mp4) {
        segment.tracks=demux.format->nb_streams;
        if (!segment.tracks||segment.tracks>2) return DirectError::Mp4Track;
        unsigned videos=0,audios=0;
        for (unsigned i=0;i<segment.tracks;++i) {
            const auto& stream=*demux.format->streams[i];
            const auto& par=*stream.codecpar;
            if (par.codec_type==AVMEDIA_TYPE_VIDEO) {
                ++videos;segment.video_codec=par.codec_id;
                segment.video_codec_name=avcodec_get_name(par.codec_id);
                segment.hevc=par.codec_id==AV_CODEC_ID_HEVC;
                if(segment.hevc) {
                    const auto* conf=par.extradata;
                    segment.source_width=par.width;
                    segment.source_height=par.height;
                    segment.color_primaries=par.color_primaries;
                    segment.color_transfer=par.color_trc;
                    segment.color_matrix=par.color_space;
                    if(par.codec_tag!=MKTAG('h','v','c','1')&&par.codec_tag!=MKTAG('h','e','v','1'))
                        return DirectError::HevcProfile;
                    if(!conf||par.extradata_size<23||par.extradata_size>65536||conf[0]!=1)
                        return DirectError::HevcConfiguration;
                    segment.h264_profile=conf[1]&31;
                    segment.h264_level=conf[12];
                    segment.hevc_tier=(conf[1]>>5)&1;
                    segment.hevc_chroma=conf[16]&3;
                    segment.hevc_luma_depth=8+(conf[17]&7);
                    segment.hevc_chroma_depth=8+(conf[18]&7);
                    if(par.color_trc==AVCOL_TRC_SMPTE2084||par.color_trc==AVCOL_TRC_ARIB_STD_B67)
                        return DirectError::HevcHdr;
                    if((conf[1]&0xdf)!=1||segment.hevc_chroma!=1||segment.hevc_luma_depth!=8||
                       segment.hevc_chroma_depth!=8||!conf[12]||conf[12]>153)
                        return DirectError::HevcProfile;
                    if(!demux.init_video(stream)) return DirectError::HevcConfiguration;
                    const auto& annex=*demux.annex_b->par_out;
                    const auto config=hevc.inspect(annex.extradata,size_t(annex.extradata_size));
                    if(!config.configuration_complete) return DirectError::HevcConfiguration;
                    segment.source_width=config.width;
                    segment.source_height=config.height;
                    if(config.profile!=1||config.bit_depth!=8) return DirectError::HevcProfile;
                    if(config.width<=0||config.height<=0||config.width>direct_hevc_max_width||
                       config.height>direct_hevc_max_height) return DirectError::HevcGeometry;
                    segment.h264_profile=config.profile;
                    segment.pixel_format="yuv420p";
                    continue;
                }
                if(par.codec_id!=AV_CODEC_ID_H264||(par.codec_tag!=MKTAG('a','v','c','1')&&par.codec_tag!=MKTAG('a','v','c','3')))
                    return DirectError::VideoCodec;
                if(!par.extradata||par.extradata_size<7||par.extradata_size>65536||
                   par.extradata[0]!=1||(par.extradata[4]&3)==2) return DirectError::Mp4Config;
                segment.h264_level = par.extradata[3];
            } else if(par.codec_type==AVMEDIA_TYPE_AUDIO) {
                ++audios;segment.audio_codec=par.codec_id;
                segment.audio_codec_name=avcodec_get_name(par.codec_id);
                if(!compatible_audio(par.codec_id,true)) segment.audio_fallback="unsupported-audio-codec";
                else if(!mp4_audio_config(par)) segment.audio_fallback="invalid-audio-config";
            }
        }
        if(audio_only) {
            if(videos!=0 || audios!=1 || segment.tracks!=1) return DirectError::Mp4Track;
            if(segment.audio_codec!=AV_CODEC_ID_AAC || segment.audio_fallback)
                return DirectError::AudioCodec;
        } else if(videos!=1||audios>1) return DirectError::Mp4Track;
    }
    const bool continuing = width != 0;
    segment.width = width;
    segment.height = height;
    int video_index = -1, audio_index = -1, result = 0;
    size_t video_sample = 0;
    int64_t edit_offset = 0;
    const std::vector<Mp4SampleTime>* video_times = nullptr;
    unsigned packets = 0;
    int64_t shortest_decode_step = 0;
    int64_t first_packet_duration = 0;
    // Reuse the active decoder across continuous segments. A new decoder
    // needs in-band parameter sets and an IDR, which may follow leading AUs.
    std::vector<uint8_t> configuration;
    bool have_sps = false, have_pps = false;
    int64_t leading_dts = AV_NOPTS_VALUE, first_video_pts = 0;
    int64_t audio_pts_anchor = AV_NOPTS_VALUE;
    int64_t last_audio_pts = AV_NOPTS_VALUE;
    int audio_samples = 0;
    unsigned aac_without_pcm = 0;
    const unsigned frames_at_start=audio.frames;
    std::vector<HlsPcm> pcm_blocks;
    // Add only decoded, timestamped PCM. Audio fallback removes any PCM from
    // the segment before it becomes visible to the playback thread.
    const auto save_pcm=[&](std::vector<uint8_t>& buffer,int64_t pts) {
        if(buffer.size()>max_segment_bytes-segment.bytes) return false;
        DirectAccessUnit pcm;
        pcm.pts_ns=pcm.dts_ns=pts;
        pcm.duration_ns=av_rescale_q(buffer.size()/4,AVRational{1,44100},AVRational{1,int(second)});
        pcm.data.swap(buffer);
        segment.bytes+=pcm.data.size();
        if(!segment.audio_packets++) segment.first_pcm_bytes=pcm.data.size();
        segment.packets.push_back(std::move(pcm));
        return true;
    };
    const auto timestamp_error = [&](bool video, const char* reason) {
        segment.timestamp_problem = reason;
        return video ? DirectError::VideoTimestamp : DirectError::AudioTimestamp;
    };
    constexpr int64_t max_timestamp = 2 * 24 * 60 * 60 * second;
    while (!cancelled && (result = av_read_frame(demux.format, demux.packet)) >= 0) {
        if (++packets > max_segment_packets) return DirectError::StreamLimit;
        AVPacket& packet = *demux.packet;
        const AVStream& stream = *demux.format->streams[packet.stream_index];
        const bool video = stream.codecpar->codec_type == AVMEDIA_TYPE_VIDEO;
        const bool is_audio = stream.codecpar->codec_type == AVMEDIA_TYPE_AUDIO;
        if(audio_only && (video || (is_audio && stream.codecpar->codec_id!=AV_CODEC_ID_AAC)))
            return DirectError::AudioCodec;
        if (!video && !is_audio) { av_packet_unref(&packet); continue; }
        if (video) {
            segment.video_codec = stream.codecpar->codec_id;
            segment.video_codec_name = avcodec_get_name(stream.codecpar->codec_id);
        }
        else {
            segment.audio_codec=stream.codecpar->codec_id;
            segment.audio_codec_name=avcodec_get_name(stream.codecpar->codec_id);
            ++segment.audio_input_packets;
            if(audio_index>=0 && packet.stream_index!=audio_index) return DirectError::MultipleTracks;
            audio_index=packet.stream_index;
        }
        if ((mp4 || audio_only) && (av_packet_get_side_data(&packet,AV_PKT_DATA_ENCRYPTION_INFO,nullptr)||
                    av_packet_get_side_data(&packet,AV_PKT_DATA_ENCRYPTION_INIT_INFO,nullptr))) return DirectError::EncryptedMedia;
        const bool new_config=mp4 && av_packet_get_side_data(&packet,AV_PKT_DATA_NEW_EXTRADATA,nullptr);
        const bool oversized=packet.size<=0||size_t(packet.size)>max_packet_bytes;
        const bool corrupt=packet.flags&AV_PKT_FLAG_CORRUPT;
        if(video) {
            if(new_config) return DirectError::Mp4Config;
            if(oversized) return DirectError::StreamLimit;
            if(corrupt) return DirectError::PacketCorrupt;
        } else {
            if(!segment.audio_fallback) {
                if(new_config) segment.audio_fallback="audio-track-change";
                else if(oversized||corrupt) segment.audio_fallback="invalid-audio-packet";
                else if(!compatible_audio(stream.codecpar->codec_id,mp4))
                    segment.audio_fallback=compatible_audio(stream.codecpar->codec_id,true)?
                        "unsupported-audio-container":"unsupported-audio-codec";
            }
            if(segment.audio_fallback) {av_packet_unref(&packet);continue;}
        }
        const AVRational ns = {1, int(second)};
        DirectAccessUnit unit;
        unit.video = video;
        if (video) {
            if (stream.codecpar->codec_id != (segment.hevc?AV_CODEC_ID_HEVC:AV_CODEC_ID_H264)) return DirectError::VideoCodec;
            if (video_index >= 0 && packet.stream_index != video_index) return DirectError::MultipleTracks;
            video_index = packet.stream_index;
            if (!video_sample && !segment.video_packets) {
                segment.video_track=stream.id;
                segment.video_timebase_num=stream.time_base.num;
                segment.video_timebase_den=stream.time_base.den;
                if(stream.time_base.num<=0||stream.time_base.den<=0) return timestamp_error(true,"timebase");
                segment.video_tick_ns=std::max<int64_t>(1,av_rescale_q(1,stream.time_base,ns));
            }
            if(mp4) {
                if(!video_times) {
                    const auto found=clocks.find(uint32_t(stream.id));
                    if(found==clocks.end()) return timestamp_error(true,"fmp4-track-clock");
                    video_times=&found->second;
                }
                if(video_sample>=video_times->size()||packet.dts==AV_NOPTS_VALUE||
                   av_rescale_q(packet.dts,stream.time_base,ns)<-second||
                   av_rescale_q(packet.dts,stream.time_base,ns)>max_timestamp)
                    return timestamp_error(true,"fmp4-sample-clock");
                const auto& sample=(*video_times)[video_sample];
                const auto source_ns=av_rescale_q(sample.dts,stream.time_base,ns);
                const auto end_ns=av_rescale_q(sample.dts+sample.duration,stream.time_base,ns);
                const auto composition_ns=av_rescale_q(sample.composition,stream.time_base,ns);
                if(source_ns<0||source_ns>max_timestamp||end_ns<source_ns||end_ns-source_ns>second||
                   !sample.duration||composition_ns< -13*second||composition_ns>13*second)
                    return timestamp_error(true,"fmp4-sample-range");
                if(!video_sample) {
                    edit_offset=packet.dts-sample.dts;
                    segment.mp4_decode_start_ns=source_ns;
                    segment.mp4_dts_offset_ns=av_rescale_q(edit_offset,stream.time_base,ns);
                } else if(source_ns<segment.mp4_decode_end_ns) {
                    return timestamp_error(true,"fmp4-fragment-overlap");
                }
                if(packet.dts-sample.dts!=edit_offset)
                    return timestamp_error(true,"fmp4-decode-origin");
                segment.mp4_decode_end_ns=end_ns;
                const auto pts=packet.dts+sample.composition;
                if(!video_sample && packet.pts!=AV_NOPTS_VALUE) {
                    const auto original_pts=av_rescale_q(packet.pts,stream.time_base,ns);
                    if(original_pts>=-second&&original_pts<=max_timestamp)
                        segment.mp4_pts_offset_ns=av_rescale_q(pts,stream.time_base,ns)-original_pts;
                }
                packet.pts=pts;
                packet.duration=sample.duration;
                ++video_sample;
            }
            if(mp4 && !demux.convert_video(stream)) return segment.hevc?DirectError::HevcConfiguration:DirectError::H264AnnexB;
            if(packet.size<=0 || size_t(packet.size)>max_packet_bytes) return DirectError::StreamLimit;
            bool keyframe=false, in_band_configuration=false;
            if(segment.hevc) {
                const auto info=hevc.inspect(packet.data,size_t(packet.size));
                if(info.vcl_type<0 && info.waiting_configuration && info.configuration_complete) {
                    av_packet_unref(&packet);
                    continue;
                }
                if(!info.valid) return DirectError::HevcConfiguration;
                if(info.parameter_sets_updated) return DirectError::TrackChange;
                if(!supported_hevc_mirror_profile(info)) return DirectError::HevcProfile;
                if(info.width<=0||info.height<=0||info.width>direct_hevc_max_width||
                   info.height>direct_hevc_max_height) return DirectError::HevcGeometry;
                if(segment.width&&(segment.width!=info.width||segment.height!=info.height))
                    return DirectError::TrackChange;
                segment.width=info.width;
                segment.height=info.height;
                keyframe=info.keyframe;
                const bool rasl=info.vcl_type==8||info.vcl_type==9;
                if(discard_hevc_rasl&&rasl){av_packet_unref(&packet);continue;}
                if(info.vcl_type!=6&&info.vcl_type!=7)
                    discard_hevc_rasl=!continuing&&!segment.video_packets&&info.vcl_type==21;
                if(keyframe) {
                    bool added=false;
                    unit.data.assign(packet.data,packet.data+packet.size);
                    if(!hevc.prepend_missing_parameter_sets(unit.data,info,added)||!ensure_hevc_aud(unit.data,info.has_aud))
                        return DirectError::HevcConfiguration;
                    segment.sps_pps=true;
                    if(segment.hevc_rap<0) segment.hevc_rap=info.vcl_type;
                }
            } else {
                const auto info = inspect_h264(packet.data, size_t(packet.size));
                if (!info.valid) return DirectError::H264AnnexB;
                if (info.width) {
                    segment.h264_profile = int(info.profile);
                    segment.pixel_format = info.chroma == 1 && info.bit_depth == 8 ? "yuv420p" : "other";
                    if (info.height > 1080 || info.width > 1920 || info.chroma != 1 || info.bit_depth != 8)
                        return DirectError::H264Format;
                    if (segment.width && (info.width != segment.width || info.height != segment.height))
                        return DirectError::TrackChange;
                    segment.width = info.width;
                    segment.height = info.height;
                }
                if (!info.configuration.empty()) {
                    if (info.width && info.pps) configuration.clear();
                    if (configuration.size() + info.configuration.size() > 65536) return DirectError::StreamLimit;
                    configuration.insert(configuration.end(), info.configuration.begin(), info.configuration.end());
                    have_sps |= info.width != 0;
                    have_pps |= info.pps;
                    segment.sps_pps |= have_sps && have_pps;
                }
                if (!info.picture) { av_packet_unref(&packet); continue; }
                keyframe=info.keyframe;
                in_band_configuration=info.width && info.pps;
            }
            segment.idr |= keyframe;
            if (!continuing && !segment.video_packets && (!keyframe || !segment.sps_pps)) {
                if (leading_dts == AV_NOPTS_VALUE && packet.dts != AV_NOPTS_VALUE) {
                    leading_dts = av_rescale_q(packet.dts, stream.time_base, ns);
                    if (leading_dts < -second || leading_dts > max_timestamp)
                        return timestamp_error(true, "out-of-range");
                }
                av_packet_unref(&packet);
                continue;
            }
            if (packet.pts == AV_NOPTS_VALUE) return timestamp_error(true, "missing-pts");
            unit.pts_ns = av_rescale_q(packet.pts, stream.time_base, ns);
            if (packet.dts == AV_NOPTS_VALUE) {
                // A random-access IDR can start the decode timeline at its
                // own PTS. Subsequent decode times still have to keep order.
                if (continuing || segment.video_packets || !keyframe) return timestamp_error(true, "missing-dts");
                unit.dts_ns = unit.pts_ns;
                ++segment.inferred_dts;
            } else {
                unit.dts_ns = av_rescale_q(packet.dts, stream.time_base, ns);
            }
            unit.duration_ns = av_rescale_q(packet.duration, stream.time_base, ns);
            if (unit.pts_ns < -second || unit.pts_ns > max_timestamp || unit.dts_ns < -second ||
                unit.dts_ns > max_timestamp || unit.duration_ns < 0 || unit.duration_ns > second)
                return timestamp_error(true, "out-of-range");
            if (segment.video_packets && unit.dts_ns < segment.last_video_dts_ns)
                return timestamp_error(true, "decode-order");
            if (segment.video_packets && unit.dts_ns == segment.last_video_dts_ns) ++segment.tied_dts;
            if (segment.video_packets) {
                const auto step=unit.dts_ns-segment.last_video_dts_ns;
                if(segment.video_packets==1||step<shortest_decode_step) shortest_decode_step=step;
            } else {
                first_packet_duration=unit.duration_ns;
                segment.first_video_dts_ns = unit.dts_ns;
                segment.starts_with_idr = keyframe;
                first_video_pts = unit.pts_ns;
                segment.first_video_pts_ns=unit.pts_ns;
            }
            segment.last_video_pts_ns=unit.pts_ns;
            segment.video_decode_end_ns=mp4?av_rescale_q(packet.dts+packet.duration,stream.time_base,ns):
                unit.dts_ns+unit.duration_ns;
            if (unit.pts_ns < unit.dts_ns) ++segment.reordered;
            segment.last_video_dts_ns = unit.dts_ns;
            ++segment.video_packets;
            if(!segment.hevc) {
                if (!in_band_configuration) unit.data.swap(configuration);
                configuration.clear();
                have_sps = have_pps = false;
            }
            if (!segment.hevc || unit.data.empty())
                unit.data.insert(unit.data.end(), packet.data, packet.data + packet.size);
        } else {
            if(mp4 || stream.codecpar->codec_id!=AV_CODEC_ID_AAC) {
                decoded_stream=&stream;
                if(continuing_init && segment.audio_input_packets==1 && stream.codecpar->codec_id==AV_CODEC_ID_OPUS) {
                    // MOV emits the dOps pre-skip at the start of each separately
                    // opened resource. It belongs to this track's first fragment.
                    size_t trim_size=0;
                    auto* trim=av_packet_get_side_data(&packet,AV_PKT_DATA_SKIP_SAMPLES,&trim_size);
                    const int initial_padding=stream.codecpar->initial_padding;
                    if(trim && trim_size==10 && initial_padding>0 && AV_RL32(trim)==unsigned(initial_padding))
                        AV_WL32(trim,0);
                }
                segment.audio_fallback=audio.decode(stream,&packet,pcm_blocks);
                segment.aac_sample_rate=audio.rate;
                segment.aac_channels=audio.channels;
                if(!segment.audio_fallback) {
                    ++segment.audio_decoded_packets;
                    for(auto& block:pcm_blocks)
                        if(!save_pcm(block.data,block.time_ns)) return DirectError::StreamLimit;
                }
                av_packet_unref(&packet);
                continue;
            }
            const auto adts = adts_aac_lc(packet);
            if (!adts.sample_rate) {
                segment.audio_fallback="invalid-adts";
                av_packet_unref(&packet);
                continue;
            }
            if (segment.aac_sample_rate && (segment.aac_sample_rate != adts.sample_rate ||
                                            segment.aac_channels != adts.channels)) {
                segment.audio_fallback="audio-track-change";
                av_packet_unref(&packet);
                continue;
            }
            segment.aac_sample_rate = adts.sample_rate;
            segment.aac_channels = adts.channels;
            const AVRational sample_time = {1, adts.sample_rate};
            // MPEG-TS timestamps the PES. Splitting ADTS access units can leave
            // subsequent frames without a timestamp until the next PES anchor.
            const int prior_anchor_samples = audio_samples;
            if (packet.pts != AV_NOPTS_VALUE) {
                audio_pts_anchor = av_rescale_q(packet.pts, stream.time_base, ns);
                audio_samples = 0;
            }
            if (audio_pts_anchor == AV_NOPTS_VALUE) return timestamp_error(false, "missing-anchor");
            unit.pts_ns = unit.dts_ns = audio_pts_anchor + av_rescale_q(audio_samples, sample_time, ns);
            if (unit.pts_ns <= last_audio_pts) {
                // Capture only clocks, once on failure. Never log the source URL or media.
                fprintf(stderr,"[direct-timeline] track=audio reason=ts-presentation-order previous-pts-ns=%lld "
                        "current-pts-ns=%lld anchor-present=%d anchor-raw-pts=%lld timebase=%d/%d "
                        "prior-anchor-samples=%d sample-rate=%d\n",
                        (long long)last_audio_pts,(long long)unit.pts_ns,int(packet.pts!=AV_NOPTS_VALUE),
                        (long long)(packet.pts!=AV_NOPTS_VALUE?packet.pts:0),stream.time_base.num,
                        stream.time_base.den,prior_anchor_samples,adts.sample_rate);
                return timestamp_error(false, "presentation-order");
            }
            last_audio_pts = unit.pts_ns;
            audio_samples += 1024;
            unit.duration_ns = av_rescale_q(1024, sample_time, ns);
            const bool decoded=aac.decode_adts(packet.data,size_t(packet.size),unit.data);
            if (!decoded) {
                segment.audio_fallback="aac-decode";
                av_packet_unref(&packet);
                continue;
            }
            ++segment.audio_decoded_packets;
            if (unit.data.empty()) {
                // The first Mux ADTS packet carries encoder data and consumes
                // a timestamp slot, while AAC returns success with no frame.
                ++segment.aac_without_pcm;
                if (++aac_without_pcm > 8) segment.audio_fallback="no-audio-pcm";
                av_packet_unref(&packet);
                continue;
            }
            aac_without_pcm = 0;
            unit.duration_ns = av_rescale_q(unit.data.size() / 4, AVRational{1, 44100}, ns);
            if (!segment.audio_packets++) segment.first_pcm_bytes = unit.data.size();
        }
        if (unit.pts_ns < -second || unit.pts_ns > max_timestamp || unit.dts_ns < -second ||
            unit.dts_ns > max_timestamp || unit.duration_ns < 0 || unit.duration_ns > second)
            return timestamp_error(video, "out-of-range");
        // A bounded B-frame reorder can span multiple seconds on very slow
        // fMP4 tracks. Use the validated sample duration for that case.
        const auto composition_limit=mp4 && video?std::max(second,4*unit.duration_ns):second;
        if (unit.pts_ns < unit.dts_ns - composition_limit || unit.pts_ns > unit.dts_ns + composition_limit)
            return timestamp_error(true, "composition-offset");
        if (unit.data.size() > max_segment_bytes - segment.bytes) return DirectError::StreamLimit;
        segment.bytes += unit.data.size();
        segment.packets.push_back(std::move(unit));
        av_packet_unref(&packet);
    }
    if (cancelled) return DirectError::FetchCancelled;
    if (result != AVERROR_EOF) return DirectError::DemuxRead;
    if(audio_only) {
        if(mp4 && drain && decoded_stream && !segment.audio_fallback) {
            segment.audio_fallback=audio.decode(*decoded_stream,nullptr,pcm_blocks);
            if(!segment.audio_fallback)
                for(auto& block:pcm_blocks)
                    if(!save_pcm(block.data,block.time_ns)) return DirectError::StreamLimit;
        }
        if(segment.audio_fallback || audio_index<0 || !segment.audio_packets || segment.packets.empty()) {
            fprintf(stderr,"[split-audio] stage=decode-error reason=%s packets=%u\n",
                    segment.audio_fallback?segment.audio_fallback:"no-audio-pcm",segment.audio_packets);
            return DirectError::AudioCodec;
        }
        segment.audio_frames=decoded_stream?audio.frames-frames_at_start:segment.audio_packets;
        std::stable_sort(segment.packets.begin(),segment.packets.end(),[](const DirectAccessUnit& a,const DirectAccessUnit& b){return a.dts_ns<b.dts_ns;});
        if(mp4) {
            int64_t previous=INT64_MIN;
            for(const auto& packet:segment.packets) {
                if(packet.video || packet.data.empty() || packet.data.size()%4 ||
                   packet.pts_ns< -second || packet.pts_ns>max_timestamp ||
                   packet.dts_ns!=packet.pts_ns || packet.duration_ns<=0 ||
                   packet.duration_ns>second || packet.pts_ns<=previous)
                    return DirectError::AudioTimestamp;
                previous=packet.pts_ns;
            }
            fprintf(stderr,"[split-fmp4] stage=audio-decoded codec=%s rate=%d channels=%d packets=%u\n",
                    segment.audio_codec_name,segment.aac_sample_rate,segment.aac_channels,segment.audio_packets);
        }
        if(segment.packets.back().dts_ns-segment.packets.front().dts_ns>13*second) return DirectError::StreamLimit;
        return DirectError::None;
    }
    if (mp4 && video_index<0) return DirectError::Mp4Track;
    if (video_times && video_sample!=video_times->size()) return timestamp_error(true,"fmp4-sample-count");
    if (video_index < 0) return DirectError::MissingH264;
    if (!segment.video_packets) return segment.hevc?DirectError::HevcConfiguration:
        segment.idr?DirectError::H264Configuration:DirectError::H264Keyframe;
    const auto mean_frame_ns=segment.video_packets>1?
        (segment.last_video_dts_ns-segment.first_video_dts_ns)/(segment.video_packets-1):first_packet_duration;
    if(mean_frame_ns>0)
        segment.input_fps_milli=int(std::min<int64_t>(240000,(second*1000+mean_frame_ns/2)/mean_frame_ns));
    if(segment.hevc && direct_hevc_uhd(segment.width,segment.height)) {
        const auto tick_ns=av_rescale_q(1,demux.format->streams[video_index]->time_base,AVRational{1,int(second)});
        const auto rounding_ns=std::max<int64_t>(0,std::min<int64_t>(tick_ns,1000000));
        const auto frame_step=segment.video_packets>1?shortest_decode_step:first_packet_duration;
        if(frame_step<hevc_uhd_min_frame_ns-rounding_ns) return DirectError::HevcFrameRate;
    }
    if(drain && decoded_stream && !segment.audio_fallback) {
        segment.audio_fallback=audio.decode(*decoded_stream,nullptr,pcm_blocks);
        if(!segment.audio_fallback)
            for(auto& block:pcm_blocks)
                if(!save_pcm(block.data,block.time_ns)) return DirectError::StreamLimit;
    }
    segment.audio_frames=decoded_stream?audio.frames-frames_at_start:segment.audio_packets;
    if(segment.audio_fallback) {
        const auto end=std::remove_if(segment.packets.begin(),segment.packets.end(),[&](const DirectAccessUnit& unit) {
            if(unit.video) return false;
            segment.bytes-=unit.data.size();
            return true;
        });
        segment.packets.erase(end,segment.packets.end());
        segment.audio_packets=0;
        segment.first_pcm_bytes=0;
    }
    if (leading_dts != AV_NOPTS_VALUE) {
        segment.skipped_ns = std::max(int64_t(0), segment.first_video_dts_ns - leading_dts);
        const auto keep = std::remove_if(segment.packets.begin(), segment.packets.end(), [&](const DirectAccessUnit& unit) {
            if (unit.video || unit.pts_ns + unit.duration_ns > first_video_pts) return false;
            segment.bytes -= unit.data.size();
            --segment.audio_packets;
            return true;
        });
        segment.packets.erase(keep, segment.packets.end());
    }
    if(!segment.audio_packets&&!segment.audio_fallback)
        segment.audio_fallback=audio_index<0?"no-audio-track":"no-audio-pcm";
    std::stable_sort(segment.packets.begin(), segment.packets.end(), [](const DirectAccessUnit& a, const DirectAccessUnit& b) {
        return a.dts_ns < b.dts_ns;
    });
    if (segment.packets.back().dts_ns - segment.packets.front().dts_ns > 13 * second) return DirectError::StreamLimit;
    return DirectError::None;
}
