#include "media.h"
#include "media_rate.h"
#include "media_payload.h"
#include "settings.h"
#include <StarfishMediaAPIs.h>
#include <AcbAPI.h>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <time.h>
#include <dlfcn.h>
#include <pulse/simple.h>
#include <thread>
#include <deque>
#include <vector>
#include <pthread.h>
#ifdef UXAIR_DIRECT_BUILD
#include "direct_starfish_error.h"
#include <cstring>
#include <map>

namespace {
std::mutex direct_callback_mutex;
std::map<uintptr_t, Media*> direct_callbacks;
uintptr_t next_direct_generation = 0;
}

void Media::direct_event(int type, int64_t value, const char* message, void* generation) {
    std::lock_guard<std::mutex> lock(direct_callback_mutex);
    const auto found = direct_callbacks.find(reinterpret_cast<uintptr_t>(generation));
    if (found == direct_callbacks.end()) return;
    const bool video_info = type == PF_EVENT_TYPE_STR_VIDEO_INFO && message && strnlen(message, 8193) <= 8192;
    event(type, value, video_info ? message : nullptr, found->second);
}
#endif

// This firmware exports a three-argument wrapper; the NDK declaration omits taskId.
extern "C" int acb_video_info(long, const char *, long *) __asm__("AcbAPI_setMediaVideoData");
struct Media::Impl {
    std::mutex mutex;
    std::string video_info;
    bool retrying=false;

    void *pulse_lib=nullptr;
    pa_simple *pulse=nullptr;
    int sample_rate=44100;
    bool pulse_attempted=false;
    bool pulse_enabled=false;
    bool separate_audio=false;
    bool worker_stop=false;

    std::thread audio_worker;
    std::mutex audio_mutex;
    pthread_cond_t audio_cv = PTHREAD_COND_INITIALIZER;
    ~Impl() { pthread_cond_destroy(&audio_cv); }
    std::deque<std::vector<uint8_t>> audio_queue;
    size_t queued_bytes=0;

    void start_worker() {
        worker_stop=false;

        audio_worker=std::thread([this]() {
            open_pulse();
            if(!pulse) return;

            while(true) {
                std::vector<uint8_t> block;

                {
                    std::unique_lock<std::mutex> lock(audio_mutex);

                    while (!worker_stop && audio_queue.empty()) {
                        int rc = pthread_cond_wait(
                            &audio_cv,
                            audio_mutex.native_handle());
                        if (rc != 0) {
                            worker_stop = true;
                            break;
                        }
                    }

                    if(worker_stop) break;

                    block.swap(audio_queue.front());
                    audio_queue.pop_front();
                    queued_bytes-=block.size();
                }

                int error=0;

                if(pulse_write(pulse,block.data(),
                               block.size(),&error)<0) {
                    fprintf(stderr,
                        "[pulse-worker] write error=%d\n",error);
                    break;
                }
            }

            close_pulse();
        });
    }

    void enqueue_audio(const void *data,size_t size) {
        std::lock_guard<std::mutex> lock(audio_mutex);

        const size_t limit=sample_rate*4/5;

        if(size>limit) return;

        while(!audio_queue.empty() &&
              queued_bytes+size>limit) {
            queued_bytes-=audio_queue.front().size();
            audio_queue.pop_front();
        }

        const uint8_t *ptr=
            static_cast<const uint8_t *>(data);

        audio_queue.emplace_back(ptr,ptr+size);
        queued_bytes+=size;

        pthread_cond_signal(&audio_cv);
    }

    void stop_worker() {
        {
            std::lock_guard<std::mutex> lock(audio_mutex);
            worker_stop=true;
            audio_queue.clear();
            queued_bytes=0;
        }

        pthread_cond_broadcast(&audio_cv);

        if(audio_worker.joinable())
            audio_worker.join();
    }

    decltype(&pa_simple_new) pulse_new=nullptr;
    decltype(&pa_simple_write) pulse_write=nullptr;
    decltype(&pa_simple_free) pulse_free=nullptr;
    decltype(&pa_simple_flush) pulse_flush=nullptr;

    void open_pulse() {
        if(pulse_attempted) return;
        pulse_attempted=true;

        pulse_lib=dlopen("libpulse-simple.so.0",
                        RTLD_NOW | RTLD_LOCAL);

        if(!pulse_lib) {
            fprintf(stderr,"[pulse] dlopen failed: %s\n",
                    dlerror());
            return;
        }

        pulse_new=reinterpret_cast<decltype(pulse_new)>(
            dlsym(pulse_lib,"pa_simple_new"));
        pulse_write=reinterpret_cast<decltype(pulse_write)>(
            dlsym(pulse_lib,"pa_simple_write"));
        pulse_free=reinterpret_cast<decltype(pulse_free)>(
            dlsym(pulse_lib,"pa_simple_free"));
        pulse_flush=reinterpret_cast<decltype(pulse_flush)>(
            dlsym(pulse_lib,"pa_simple_flush"));

        if(!pulse_new || !pulse_write ||
           !pulse_free || !pulse_flush) {
            fprintf(stderr,"[pulse] missing symbols\n");
            return;
        }

        pa_sample_spec spec={
            PA_SAMPLE_S16LE,
            static_cast<uint32_t>(sample_rate),
            2
        };

        pa_buffer_attr attr={
            uint32_t(-1),
            uint32_t(sample_rate * 4 / 10),
            uint32_t(-1),
            uint32_t(-1),
            uint32_t(-1)
        };

        int error=0;

        pulse=pulse_new(
            "unix:/var/run/pulse/native",
            "UxAir",
            PA_STREAM_PLAYBACK,
            "pcm_output",
            "AirPlay Audio",
            &spec,
            nullptr,
            &attr,
            &error
        );

        fprintf(stderr,
            "[pulse] open success=%d error=%d rate=%d\n",
            pulse != nullptr,error,sample_rate);
    }

    void close_pulse() {
        if(pulse && pulse_free) pulse_free(pulse);
        pulse=nullptr;
        if(pulse_lib) dlclose(pulse_lib);
        pulse_lib=nullptr;
        pulse_attempted=false;
    }
};
static int video_info_number(const char *message, const char *field) {
    if(!message) return 0;
    std::string text(message);
    size_t pos=text.find(field);
    if(pos==std::string::npos) return 0;
    pos=text.find(':',pos);
    if(pos==std::string::npos) return 0;
    char *end=nullptr;
    long value=strtol(text.c_str()+pos+1,&end,10);
    return end!=text.c_str()+pos+1 && value>0 && value<=4096 ? int(value) : 0;
}
static int64_t monotonic_ns() { timespec t; clock_gettime(CLOCK_MONOTONIC,&t); return int64_t(t.tv_sec)*1000000000LL+t.tv_nsec; }
Media::Media() : impl_(new Impl) {}
Media::~Media() { close(); delete impl_; }
static void acb_event(long, long, long event, long app, long play, const char *reply) {
    fprintf(stderr, "[acb] event=%ld app=%ld play=%ld %s\n", event, app, play, reply ? reply : "");
}
#ifdef UXAIR_DIRECT_BUILD
static void direct_acb_event(long, long, long event, long app, long play, const char *) {
    fprintf(stderr, "[direct-player] stage=acb-callback event=%ld app-state=%ld play-state=%ld\n", event, app, play);
}
#endif
void Media::event(int type, int64_t value, const char *message, void *user) {
    Media *m = static_cast<Media *>(user);
    if (type == PF_EVENT_TYPE_FRAMEREADY) {
        m->last_frame_event_ns=monotonic_ns();
#ifdef UXAIR_DIRECT_BUILD
        if (m->direct_load_shape_) {
            m->direct_frame_pts_ns_=value;
            if (m->frames.fetch_add(1)==0)
                fprintf(stderr, "[direct-player] stage=first-decoder-frame owner=callback ready=%d playing=%d pts-ns=%lld\n",
                        int(m->ready.load()), int(m->playing.load()), (long long)value);
            return;
        }
#endif
        ++m->frames;
        return;
    }
    if (type == PF_EVENT_TYPE_INT_NEED_DATA || type == PF_EVENT_TYPE_INT_ENOUGH_DATA || type == PF_EVENT_TYPE_INT_BUFFERLOW || type == 0x2a) return;
#ifdef UXAIR_DIRECT_BUILD
    if (m->direct_load_shape_)
        fprintf(stderr, "[smp] event=0x%x value=%lld\n", type, (long long)value);
    else
#endif
        fprintf(stderr, "[smp] event=0x%x value=%lld %s\n", type, (long long)value, message ? message : "");
    if (type == PF_EVENT_TYPE_STR_RESOURCE_INFO)
        fprintf(stderr,"[media-state] resource-info event=0x%x load-completed=0\n",type);
    switch (type) {
    case PF_EVENT_TYPE_STR_STATE_UPDATE__LOADCOMPLETED:
        m->ready = true;
        fprintf(stderr,"[media-state] load-completed event=0x%x\n",type);
#ifdef UXAIR_DIRECT_BUILD
        if (m->direct_load_shape_) fprintf(stderr,"[direct-player] stage=load-completed owner=callback\n");
#endif
        break;
    case PF_EVENT_TYPE_STR_STATE_UPDATE__PLAYING:
        m->playing = true;
        fprintf(stderr,"[media-state] playing event=0x%x\n",type);
#ifdef UXAIR_DIRECT_BUILD
        if (m->direct_load_shape_) {
            m->direct_backend_paused_ = false;
            fprintf(stderr,"[direct-player] stage=playing owner=callback\n");
        }
#endif
        break;
    case 0x1b: // PF_EVENT_TYPE_STR_STATE_UPDATE__PAUSED on the Starfish ABI
#ifdef UXAIR_DIRECT_BUILD
        if (m->direct_load_shape_) m->direct_backend_paused_ = true;
#endif
        break;
    case PF_EVENT_TYPE_STR_STATE_UPDATE__ENDOFSTREAM: m->ended = true; break;
    case PF_EVENT_TYPE_INT_ERROR:
    case PF_EVENT_TYPE_STR_ERROR: m->failed = true; break;
    case PF_EVENT_TYPE_STR_VIDEO_INFO:
        if (message) {
            m->video_info_width=video_info_number(message,"\"width\"");
            m->video_info_height=video_info_number(message,"\"height\"");
            std::lock_guard<std::mutex> lock(m->impl_->mutex);
            m->impl_->video_info = message;
            m->video_info_pending_ = true;
        }
        break;
    default: break;
    }
}
bool Media::open(const char *app_id, int width, int height, bool audio, int rate,
                 int video_source_buffer_bytes, int canvas_width, int canvas_height, MirrorCodec codec, int max_fps, bool audio_only) {
    open_failure_=MediaOpenFailure::None;
    MediaRateFields frame_rate;
    if ((!audio_only && (width<=0 || height<=0 || video_source_buffer_bytes<1048576 || video_source_buffer_bytes>2097152)) ||
        !media_rate_fields(max_fps,frame_rate) ||
        (!audio_only && codec==MirrorCodec::H264 && int64_t(width)*height>1920*1080) ||
        (!audio_only && codec==MirrorCodec::ExperimentalHevc && int64_t(width)*height>3840*2160)) {
        open_failure_=MediaOpenFailure::InvalidConfiguration;
        fprintf(stderr,"[media-init] failure=invalid-configuration\n");
        return false;
    }
    VideoWindow window={};
    if(!audio_only) {
        if (!canvas_width) canvas_width=width;
        if (!canvas_height) canvas_height=height;
        window=fit_video_window(width,height,canvas_width,canvas_height);
        if (!window.width || !window.height) {
            open_failure_=MediaOpenFailure::InvalidConfiguration;
            fprintf(stderr,"[media-init] failure=invalid-display-window\n");
            return false;
        }
    }
    close();
#ifdef UXAIR_DIRECT_BUILD
    if (direct_load_shape_ && !direct_released_) {
        open_failure_ = MediaOpenFailure::StarfishLoad;
        return false;
    }
#endif
    ready = playing = ended = failed = false;
    frames = 0;
    video_info_width=video_info_height=0;
    acb_window_width=window.width;acb_window_height=window.height;
    last_frame_event_ns = 0;
    feed_video_accepted=feed_audio_accepted=0;
    feed_video_retries=feed_audio_retries=0;
    feed_video_rejected=0;
    feed_calls=0;
    feed_time_ns=feed_max_time_ns=0;
    play_attempts_=0;impl_->retrying=false;
    impl_->sample_rate=rate;
    impl_->pulse_enabled=audio_only;
    impl_->separate_audio=audio && !audio_only && max_fps==60;
#ifdef UXAIR_DIRECT_BUILD
    // DirectBufferstream prerolls PCM and tracks its own buffered clock.
    // Keep that path unchanged until a timestamp-aware backend is tested.
    if (direct_load_shape_) {
        impl_->pulse_enabled=false;
        impl_->separate_audio=false;
    }
#endif
    fprintf(stderr,"[pulse-mode] separate_audio=%d\n",int(impl_->separate_audio));
    int64_t phase=monotonic_ns();
    fprintf(stderr,"[media-init] ACB create begin\n");
    acb_ = AcbAPI_create();
    fprintf(stderr,"[media-init] ACB create end ms=%.2f\n",(monotonic_ns()-phase)/1e6);
    if(!acb_) {
        open_failure_=MediaOpenFailure::AcbCreate;
        fprintf(stderr,"[media-init] failure=acb-create\n");
        close();return false;
    }
    phase=monotonic_ns();
    fprintf(stderr,"[media-init] ACB initialize begin\n");
    const auto acb_callback =
#ifdef UXAIR_DIRECT_BUILD
        direct_load_shape_ ? direct_acb_event :
#endif
        acb_event;
    if (!AcbAPI_initialize(acb_, PLAYER_TYPE_MSE, app_id, acb_callback)) {
        open_failure_=MediaOpenFailure::AcbInitialize;
        fprintf(stderr, "[media] ACB initialization failed\n"); close(); return false;
    }
    fprintf(stderr,"[media-init] ACB initialize end ms=%.2f\n",(monotonic_ns()-phase)/1e6);
    phase=monotonic_ns();
    fprintf(stderr,"[media-init] Starfish construct begin\n");
    api_ = new StarfishMediaAPIs(nullptr);
    fprintf(stderr,"[media-init] Starfish construct end ms=%.2f\n",(monotonic_ns()-phase)/1e6);
    phase=monotonic_ns();
    fprintf(stderr,"[media-init] ACB media ID begin\n");
    if (!AcbAPI_setMediaId(acb_, api_->getMediaID())) {
        open_failure_=MediaOpenFailure::MediaIdRegistration;
        fprintf(stderr, "[media] ACB media registration failed\n"); close(); return false;
    }
    fprintf(stderr,"[media-init] ACB media ID end ms=%.2f\n",(monotonic_ns()-phase)/1e6);
    const std::string payload=starfish_load_payload(app_id,codec==MirrorCodec::ExperimentalHevc?"H265":"H264",
        width,height,audio && !impl_->separate_audio,rate,video_source_buffer_bytes,frame_rate,audio_only
#ifdef UXAIR_DIRECT_BUILD
        ,direct_load_shape_?direct_decode_target_ns_:0
#endif
        );
#ifdef UXAIR_DIRECT_BUILD
    direct_frame_pts_ns_=-1;
#endif
    fprintf(stderr,"[media-identity] acb-app-id=%s starfish-app-id=%s source=shared-runtime-id\n",app_id,app_id);
#ifdef UXAIR_DIRECT_BUILD
    if (direct_load_shape_) {
        fprintf(stderr, "[direct-player] load-schema api=StarfishMediaAPIs::Load contract=BUFFERSTREAM acb-role=MSE source=demuxed-hls video=%s audio=%s uri=absent request-plugins=absent fields=%s\n",
                codec==MirrorCodec::ExperimentalHevc?"H265":"H264",audio?"PCM":"disabled",direct_load_shape_(payload.c_str()).c_str());
        {
            std::lock_guard<std::mutex> lock(direct_callback_mutex);
            if (++next_direct_generation == 0) ++next_direct_generation;
            callback_generation_ = next_direct_generation;
            direct_callbacks.emplace(callback_generation_, this);
        }
        phase = monotonic_ns();
        fprintf(stderr, "[direct-player] stage=load-request owner=ui backend=bufferstream\n");
        try {
            loaded_ = api_->Load(payload.c_str(), direct_event, reinterpret_cast<void*>(callback_generation_));
        } catch (const std::bad_alloc&) {
            throw;
        } catch (const std::exception& error) {
            direct_starfish_exception("bufferstream", "load", error);
            direct_load_uncertain_ = true;
        }
    } else
#endif
    {
        fprintf(stderr, "[media] Load mode=%s max_fps=%d %s\n", audio_only?"audio-only":"mirroring",max_fps,payload.c_str());
        phase=monotonic_ns();
        loaded_ = api_->Load(payload.c_str(), event, this);
    }
    fprintf(stderr,"[media-init] Starfish Load end ms=%.2f success=%d\n",(monotonic_ns()-phase)/1e6,int(loaded_));
#ifdef UXAIR_DIRECT_BUILD
    if (direct_load_shape_)
        fprintf(stderr, "[direct-player] stage=load-returned owner=ui accepted=%d ready=%d\n",
                int(loaded_), int(ready.load()));
#endif
    if (!loaded_) { open_failure_=MediaOpenFailure::StarfishLoad;close(); return false; }
    phase=monotonic_ns();
    if(!audio_only) {
        const int result = AcbAPI_setDisplayWindow(acb_, window.x, window.y, window.width, window.height, true, &task_);
        fprintf(stderr,"[media-init] ACB display window=%d,%d %dx%d source=%dx%d end ms=%.2f\n",
                window.x,window.y,window.width,window.height,width,height,(monotonic_ns()-phase)/1e6);
#ifdef UXAIR_DIRECT_BUILD
        if (direct_load_shape_) fprintf(stderr,"[direct-player] stage=acb-display owner=ui result=%d\n",result);
#else
        (void)result;
#endif
    } else fprintf(stderr,"[media-init] audio-only session has no ACB video window\n");
    return true;
}
void Media::tick() {
    if (!api_ || !loaded_ || failed) return;
    if (ready && !sink_attached_) {
        fprintf(stderr,"[media-init] ACB sink and loaded state begin\n");
        const int sink = AcbAPI_setSinkType(acb_, SINK_TYPE_MAIN);
        const int state = AcbAPI_setState(acb_, APPSTATE_FOREGROUND, PLAYSTATE_LOADED, &task_);
        fprintf(stderr,"[media-init] ACB sink and loaded state end sink-result=%d state-result=%d\n",sink,state);
        sink_attached_ = true;
    }
    if (video_info_pending_.exchange(false)) {
        std::string video_info;
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            video_info = impl_->video_info;
        }
        fprintf(stderr,"[media-init] ACB video info begin\n");
        int result=acb_video_info(acb_, video_info.c_str(), &task_);
        fprintf(stderr,"[media-init] ACB video info end result=%d\n",result);
    }
    if (ready && !play_requested_
#ifdef UXAIR_DIRECT_BUILD
        && (!direct_load_shape_ || !direct_start_held_)
#endif
    ) {
        ++play_attempts_;
        if(play_attempts_==1 || play_attempts_%100==0)fprintf(stderr,"[media-init] Starfish Play attempt=%u\n",play_attempts_);
#ifdef UXAIR_DIRECT_BUILD
        if (direct_load_shape_) {
            try {
                play_requested_ = api_->Play();
            } catch (const std::bad_alloc&) {
                throw;
            } catch (const std::exception& error) {
                direct_starfish_exception("bufferstream", "play", error);
                failed = true;
                return;
            }
            if (play_attempts_ == 1 || play_requested_)
                fprintf(stderr,"[direct-player] stage=play-request owner=ui attempt=%u accepted=%d ready=1\n",
                        play_attempts_, int(play_requested_));
        } else
#endif
            play_requested_ = api_->Play();
        if(play_requested_)fprintf(stderr,"[media-init] Starfish Play accepted after %u attempts\n",play_attempts_);
    }
    if (playing && sink_attached_ && !acb_playing_) {
        fprintf(stderr,"[media-init] ACB playing state begin\n");
        AcbAPI_setState(acb_, APPSTATE_FOREGROUND, PLAYSTATE_PLAYING, &task_);
        fprintf(stderr,"[media-init] ACB playing state end\n");
        // ACB only needs the transition once; playing remains observable by the caller.
        acb_playing_=true;
    }
}
FeedResult Media::feed(const void *data, size_t size, int64_t pts_ns, bool video) {
    if(!video && impl_->separate_audio) {
        if(failed || !loaded_ || !data || !size)
            return FeedResult::Error;

        if(!impl_->audio_worker.joinable())
            impl_->start_worker();

        impl_->enqueue_audio(data,size);
        ++feed_audio_accepted;

        return FeedResult::Accepted;
    }
    if (!api_ || !loaded_ || failed || !data || !size) {
        if(video)++feed_video_rejected;
        return FeedResult::Error;
    }
    struct timespec before, after;
    clock_gettime(CLOCK_MONOTONIC, &before);
    char payload[200];
    snprintf(payload, sizeof(payload), "{\"bufferAddr\":\"%p\",\"bufferSize\":%zu,\"pts\":%lld,\"esData\":%d}",
             data, size, (long long)pts_ns, video ? 1 : 2);
    std::string reply;
#ifdef UXAIR_DIRECT_BUILD
    if (direct_load_shape_) {
        try {
            reply = api_->Feed(payload);
        } catch (const std::bad_alloc&) {
            throw;
        } catch (const std::exception& error) {
            direct_starfish_exception("bufferstream", "feed", error);
            return FeedResult::Error;
        }
    } else
#endif
        reply = api_->Feed(payload);
    clock_gettime(CLOCK_MONOTONIC, &after);
    int64_t elapsed_signed=int64_t(after.tv_sec-before.tv_sec)*1000000000LL+int64_t(after.tv_nsec-before.tv_nsec);
    uint64_t elapsed=elapsed_signed>0?uint64_t(elapsed_signed):0;
    ++feed_calls;
    feed_time_ns.fetch_add(elapsed);
    uint64_t previous=feed_max_time_ns.load();
    while(previous<elapsed&&!feed_max_time_ns.compare_exchange_weak(previous,elapsed)) {}
    if (reply.find("Ok") != std::string::npos) {
        if(!video && impl_->pulse_enabled) {
            impl_->open_pulse();

            if(impl_->pulse) {
                int error=0;
                if(impl_->pulse_write(
                    impl_->pulse,data,size,&error)<0) {
                    fprintf(stderr,
                        "[pulse] write failed error=%d\n",error);
                    impl_->close_pulse();
                    impl_->pulse_attempted=true;
                }
            }
        }
        impl_->retrying=false;
        (video?feed_video_accepted:feed_audio_accepted).fetch_add(1);
        return FeedResult::Accepted;
    }
    if (reply.find("BufferFull") != std::string::npos || reply.find("Pending") != std::string::npos) {
        if(!impl_->retrying)fprintf(stderr,"[media] feed retry kind=%s reply_class=%s ready=%d playing=%d\n",
            video?"video":"audio",reply.find("BufferFull")!=std::string::npos?"BufferFull":"Pending",
            int(ready.load()),int(playing.load()));
        impl_->retrying=true;
        (video?feed_video_retries:feed_audio_retries).fetch_add(1);
        return FeedResult::Retry;
    }
#ifdef UXAIR_DIRECT_BUILD
    if (direct_load_shape_)
        fprintf(stderr, "[media] feed rejected kind=%s ready=%d playing=%d reply-class=%s\n",
                video?"video":"audio", int(ready.load()), int(playing.load()), reply.empty()?"empty":"other");
    else
#endif
        fprintf(stderr, "[media] Feed rejected: %s\n", reply.c_str());
    if(video)++feed_video_rejected;
    return FeedResult::Error;
}
void Media::eos() { if (api_ && loaded_) api_->pushEOS(); }
void Media::pause(bool paused) {if(api_&&loaded_) {fprintf(stderr,"[media-state] pause-request=%d ready=%d playing=%d\n",int(paused),int(ready.load()),int(playing.load()));if(paused)api_->Pause();else api_->Play();}}
#ifdef UXAIR_DIRECT_BUILD
bool Media::direct_set_paused(bool paused) {
    if (!api_ || !loaded_ || failed) return false;
    try {
        return paused ? api_->Pause() : api_->Play();
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception& error) {
        direct_starfish_exception("bufferstream", paused ? "pause" : "resume", error);
        return false;
    }
}
#endif
void Media::close() {
    impl_->stop_worker();
    impl_->close_pulse();
    impl_->separate_audio=false;
    impl_->pulse_enabled=false;
#ifdef UXAIR_DIRECT_BUILD
    direct_start_held_ = false;
    if (callback_generation_) {
        std::lock_guard<std::mutex> lock(direct_callback_mutex);
        direct_callbacks.erase(callback_generation_);
        callback_generation_ = 0;
    }
#endif
    bool unload_state = loaded_;
#ifdef UXAIR_DIRECT_BUILD
    unload_state = unload_state || direct_load_uncertain_;
#endif
    if(acb_ && unload_state) AcbAPI_setState(acb_,APPSTATE_FOREGROUND,PLAYSTATE_UNLOADED,&task_);
    if (api_) {
#ifdef UXAIR_DIRECT_BUILD
        if (direct_load_shape_) {
            if (loaded_ || direct_load_uncertain_) {
                bool unloaded = false;
                try {
                    unloaded = api_->Unload();
                } catch (const std::bad_alloc&) {
                    throw;
                } catch (const std::exception& error) {
                    direct_starfish_exception("bufferstream", "unload", error);
                }
                direct_released_ = unloaded;
                fprintf(stderr, "[direct-player] backend=bufferstream stage=unload result=%d\n", int(unloaded));
            }
            direct_load_uncertain_ = false;
        } else
#endif
        if (loaded_) { api_->Unload(); fprintf(stderr, "[media] unloaded\n"); }
        delete api_; api_ = nullptr;
    }
    if (acb_) {
        AcbAPI_finalize(acb_); AcbAPI_destroy(acb_); acb_ = 0;
        fprintf(stderr, "[media] ACB released\n");
    }
    loaded_ = sink_attached_ = play_requested_ = acb_playing_ = false;
#ifdef UXAIR_DIRECT_BUILD
    if (direct_load_shape_) {
        ready = playing = ended = false;
        direct_backend_paused_ = false;
    }
#endif
    play_attempts_=0;
    video_info_pending_ = false;
}
