#pragma once
#include "direct_video.h"
#include <cassert>

// Replay the session/timer boundary. No sender, network, decoder or sleeps.
static void direct_idle_after_reverse_loss() {
    enum Case { HealthyThenStalled, Paused, Loading, NoFrame, NotRunning,
                OtherGeneration, PendingStop, LostPlay, NoReverseFailure, ReboundClean, ReboundFailed, Legacy };
    for(Case which : {HealthyThenStalled, Paused, Loading, NoFrame, NotRunning,
                      OtherGeneration, PendingStop, LostPlay, NoReverseFailure, ReboundClean, ReboundFailed, Legacy}) {
        DirectSession session;
        const std::string owner="test-owner", controller(32,'x');
        const bool authenticated=which!=Legacy;
        const uintptr_t play=authenticated?11:0, reverse=12;
        const auto request=[&](const char* route,const std::string& body) {
            return session.request(owner,"POST",route,"text/parameters",body,false,
                                   authenticated?controller:std::string(),play);
        };
        if(authenticated && which!=NoReverseFailure)
            assert(session.bind_encrypted_reverse(owner,controller,reverse));
        assert(request("/play","Content-Location: https://media.example/watch.m3u8\r\n").status==200);
        DirectCommand cmd;
        assert(session.take(cmd) && cmd.kind==DirectCommandKind::Play);
        const auto gen=cmd.generation;
        const auto now=cmd.admitted_ms+40000;
        if(authenticated && which!=NoReverseFailure) session.connection_lost(reverse,true);
        if(which==ReboundClean || which==ReboundFailed) {
            assert(session.bind_encrypted_reverse(owner,controller,reverse+1));
            session.connection_lost(reverse+1,which==ReboundFailed);
        }
        DirectSnapshot s;
        s.generation=gen;
        s.decoder_generation=1;
        s.state=which==Paused?DirectState::Paused:which==Loading?DirectState::Loading:DirectState::Playing;
        s.backend=DirectBackend::Bufferstream;
        s.backend_running=which!=NotRunning;
        s.frame_observed=which!=NoFrame;
        s.frame_age_ms=91;
        s.sampled_ms=now;
        if(which==OtherGeneration) ++s.generation;
        assert(session.publish(s)==(which!=OtherGeneration));
        if(which==PendingStop) {
            assert(request("/stop","").status==200);
            assert(!session.check_timeout(now));
            assert(session.take(cmd) && cmd.origin==DirectOrigin::SenderStop);
        } else if(which==LostPlay) {
            session.connection_lost(play);
            assert(!session.check_timeout(now));
            assert(session.take(cmd) && cmd.origin==DirectOrigin::SenderDisconnect);
        } else {
            if(which==HealthyThenStalled || which==ReboundFailed) {
                assert(!session.check_timeout(now) && !session.take(cmd));
                // No newer observation. A once-healthy frame cannot renew a lease.
                assert(!session.check_timeout(now+29908));
                assert(session.check_timeout(now+29909));
            } else assert(session.check_timeout(now));
            assert(session.take(cmd) && cmd.origin==DirectOrigin::ReceiverTimeout);
        }
    }
}
