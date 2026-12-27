#include "FramePacer.h"
#include "FrameCommit.h"
#include <chrono>
#include <iomanip>
#include <iostream>
#include <limits>
#include <stdexcept>

using action75::FramePacer;
using namespace std::chrono;
using namespace std::chrono_literals;
void check(bool v,const char* why) { if(!v) throw std::runtime_error(why); }

struct Timing {
    unsigned count=0;
    double gapMinMs=std::numeric_limits<double>::infinity(),gapMaxMs=0;
    double lastMs=0;
    void add(FramePacer::Time now) {
        const double ms=duration<double,std::milli>(now.time_since_epoch()).count();
        if(count){const double gap=ms-lastMs;gapMinMs=std::min(gapMinMs,gap);gapMaxMs=std::max(gapMaxMs,gap);}
        lastMs=ms;++count;
    }
};

Timing cadence(unsigned fps, bool jitter, bool stall) {
    FramePacer pacer;
    FramePacer::Time now{};
    const auto p=FramePacer::period(fps);
    Timing t;
    check(pacer.plan(now,true,false,true).due,"first active frame must be immediate");
    for (unsigned i=0;i<=fps*10;++i) {
        check(pacer.plan(now,true,false,true).due,"timer not due");
        t.add(now);
        pacer.rendered(now,fps,true);
        const auto next=pacer.plan(now,true,false,true);
        check(!next.due&&next.timed&&next.remaining>FramePacer::Duration::zero(),"missing positive deadline");
        if (i==fps*5 && stall) now+=next.remaining+62ms;
        else now+=next.remaining+(jitter?250us:0us);
    }
    constexpr double epsilon=0.001;
    const double nominal=duration<double,std::milli>(p).count();
    check(t.count==fps*10+1,"cadence lost events");
    check(t.gapMinMs+epsilon>=nominal*.5,"post-stall catch-up burst");
    if(!stall) {
        check(t.lastMs<10001,"phase drift accumulated under small jitter");
        check(t.gapMaxMs<=nominal+.251,"timer overshoot");
    }
    return t;
}

Timing messagePressure(unsigned fps, unsigned constraint, bool saturated) {
    FramePacer pacer;
    FramePacer::Time now{0ns};
    const auto arrivesEvery=saturated?40us:1ms; // 25,000 or 1,000 messages/s, synthetic only
    constexpr auto dispatchCost=65us;
    constexpr auto sourceEnds=2000ms;
    constexpr auto ends=3500ms;
    std::int64_t consumed=0;
    auto arrived=[&](FramePacer::Time tt) {
        return std::min(duration_cast<nanoseconds>(tt.time_since_epoch()).count(),
                         duration_cast<nanoseconds>(sourceEnds).count() - 1)
            / duration_cast<nanoseconds>(arrivesEvery).count();
    };
    Timing t;
    while(now.time_since_epoch()<ends) {
        unsigned batch=0;
        const auto limit=now+1ms;
        while(consumed<arrived(now) && (!constraint || batch<64u)) {
            now+=dispatchCost;
            ++consumed;++batch;
            if (constraint==2 && now>=limit) break;
        }
        const auto p=pacer.plan(now,true,false,true);
        if(p.due) { t.add(now);pacer.rendered(now,fps,true);continue; }
        if(consumed<arrived(now)) continue; // do not wait with queued messages
        const auto due=now+p.remaining;
        const auto nextArrival=FramePacer::Time{(consumed+1)*arrivesEvery};
        now=(nextArrival.time_since_epoch()<sourceEnds)?std::min(due,nextArrival):due;
    }
    check(t.count>1,"render never resumed");
    if (saturated&&constraint) check(t.gapMaxMs<45,"bounded pumping starves the timed render");
    if (saturated&&!constraint) check(t.gapMaxMs>3000,"storm model does not exercise starvation");
    if (saturated&&constraint==2) {
        const auto pMs=duration<double,std::milli>(FramePacer::period(fps)).count();
        check(t.gapMaxMs<pMs+1.1,"1ms budget did not cap synthetic timer lag");
    }
    return t;
}

void edges() {
    FramePacer pacer;
    FramePacer::Time now{};
    check(!pacer.plan(now,true,false,false).timed,"idle periodic deadline");
    check(!pacer.plan(now,false,true,true).due,"hidden dirty scene must not render");
    check(pacer.plan(now,true,true,false).due,"dirty static scene must draw once");
    pacer.rendered(now,60,false);
    check(!pacer.plan(now,true,false,false).due,"static second draw");
    pacer.rendered(now,60,true);
    check(!pacer.plan(now+1ms,true,false,true).due,"active due too early");
    const auto normal = pacer.plan(now, true, false, true);
    check(pacer.plan(now, true, false, true, 1ms).remaining == normal.remaining,
          "a short plugin interval bypassed the cap");
    check(pacer.plan(now, true, true, true, 1ms).remaining == normal.remaining,
          "a dirty frame bypassed the cap for a short plugin interval");
    check(pacer.plan(now, true, false, true, 33ms).remaining == 33ms,
          "a long plugin interval did not slow the cadence");
    check(!pacer.plan(now+33ms,false,false,true,33ms).due,"interval woke an unavailable output");
    check(pacer.plan(now, true, true, true, 70ms).remaining == normal.remaining,
          "a low-frequency input wake bypassed the player cap");
    check(pacer.plan(now+17ms, true, true, true, 70ms).due &&
          !pacer.plan(now+17ms, true, false, true, 70ms).due,
          "a low-frequency key wake must advance only an invalidated frame");
    check(pacer.plan(now+1ms,true,true,true).due,"active dirty not immediate");
    pacer.rendered(now+1ms,60,false);
    check(!pacer.plan(now+2ms,true,false,false).timed,"finished animation retains timer");
    check(pacer.plan(now+20s,true,false,true).due,"first hit after idle not immediate");
    check(FramePacer::ceilingMilliseconds(1ns)==1,"sub-ms timeout rounded downward");
    check(FramePacer::ceilingMilliseconds(1000001ns)==2,"fractional ms timeout rounded downward");
    check(FramePacer::relativeHundredNanoseconds(101ns)==-2,"invalid relative timeout rounding");
    check(FramePacer::relativeHundredNanoseconds(0ns)==-1,"zero timeout raw tick");
}

void inputRateCap() {
 for(unsigned fps:{30,60,120}) {
  FramePacer pacer;FramePacer::Time now{};const auto ends=now+10s;
  auto nextInput=now;unsigned count=0;Timing timing;
  while(now<ends){
   if(now>=nextInput)nextInput+=25ms; // continuous motion: keys do not force dirty
   pacer.setRate(fps);const auto plan=pacer.plan(now,true,false,true);
   if(plan.due){timing.add(now);++count;pacer.rendered(now,fps,true);continue;}
   now=std::min(now+plan.remaining,nextInput);
  }
  check(count<=fps*10+1,"40Hz input exceeded the selected frame cap");
  check(timing.gapMinMs+0.001>=1000./fps,"input inserted an early frame");
 }
 FramePacer pacer;FramePacer::Time now{};
 pacer.rendered(now,30,true);pacer.setRate(120);
 check(!pacer.plan(now+3ms,true,false,true).due,"idle wake ignored active cap");
 check(pacer.plan(now+FramePacer::period(120),true,false,true).due,"idle wake waited for old 30fps deadline");
 pacer.rendered(now,120,true);pacer.setRate(30);
 check(!pacer.plan(now+20ms,true,false,true).due,"idle did not reduce cadence");
}

// Unlike a synchronous draw, an async continuation always looks dirty
// because FrameCommit::needed() includes the frame in flight. It must not
// pay another full frame period starting from the completion timestamp.
void asynchronousFrames() {
    for (const auto delay : {1ms, 3ms, 6ms, 10ms, 15ms}) {
        FramePacer pacer;
        action75::FrameCommit frame;
        FramePacer::Time now{};
        const auto period = FramePacer::period(60);
        unsigned completed = 0;
        while (now.time_since_epoch() < 10s) {
            const auto plan = pacer.plan(now, true, frame.needed(), true);
            if (!plan.due) {
                check(plan.timed && plan.remaining > 0ns, "lost async frame deadline");
                now += plan.remaining + 250us;
                continue;
            }
            pacer.startFrame(now, frame.needed());
            frame.begin();
            now += delay;
            check(frame.needed() && frame.canSubmit(), "missing active delayed frame");
            check(frame.complete(action75::FrameCommit::Result::Accepted), "delayed frame not accepted");
            pacer.finishFrame(60, true);
            ++completed;
            const auto next = pacer.plan(now, true, frame.needed(), true);
            check(next.timed && next.remaining + delay <= period, "async wait added to the frame period");
        }
        check(completed == 600, "async frame pacing drifted under jitter");
    }
    FramePacer pacer;
    FramePacer::Time start{};
    pacer.startFrame(start, true);
    pacer.finishFrame(60, true);
    check(pacer.plan(start + 6ms, true, false, true, 70ms).remaining == 64ms,
          "delayed frame changed the plugin interval");
    check(pacer.plan(start + 32ms, true, false, true).due, "over-budget async frame waited twice");
    pacer.startFrame(start + 32ms, false);
    pacer.finishFrame(60, true);
    check(pacer.plan(start + 32ms, true, false, true).remaining == FramePacer::period(60),
          "over-budget frame caused a catch-up burst");
    // A revoked frame has no finish. The replacement owns its own clock.
    pacer.startFrame(start + 50ms, false);
    pacer.reset();
    pacer.startFrame(start + 2s, true);
    pacer.finishFrame(60, true);
    check(!pacer.plan(start + 2s, true, false, true).due, "replacement inherited stale frame timing");
}

void completionWake() {
    FramePacer pacer;
    FramePacer::Time now{};
    pacer.rendered(now, 60, true);
    pacer.servicedPendingWork(now, true);
    const auto pending = [&](auto at, bool event) {
        return pacer.plan(at, true, true, true, {}, true, event);
    };
    check(pending(now, true).remaining == 8ms, "event wait kept the fast poll");
    check(pending(now, false).remaining == 1ms, "poll fallback delayed a keyed mutex");
    for (auto elapsed = 0us; elapsed < 8ms; elapsed += 100us)
        check(pending(now + elapsed, true).remaining == 8ms - elapsed, "message wake moved the watchdog");
    check(pending(now + 8ms, true).due, "lost completion signal blocked timeout recovery");
    pacer.servicedPendingWork(now + 8ms, true);
    pacer.completionSignaled();
    check(pending(now + 8100us, true).due, "signaled reply waited for the watchdog");
    pacer.servicedPendingWork(now + 8100us, true);
    check(!pending(now + 8200us, false).due, "reply bypassed the next GPU poll throttle");
    pacer.servicedPendingWork(now + 9100us, false);
    check(pacer.plan(now + 9100us, true, false, true).remaining == FramePacer::period(60) - 9100us,
          "notification restarted the animation clock");
    check(!pacer.plan(now + 9100us, true, false, false).timed, "notification leaked a static timer");
}

// Real Player uses this same plan for pending callback, mutex and fence
// service. Model a frame whose worker/GPU cannot finish for 1.4ms, then a
// long fault, callback-only drain and static idle. No artificial early frame.
void pendingServiceCadence() {
    for (unsigned fps : {30u, 60u, 120u}) {
        FramePacer pacer;
        FramePacer::Time now{};
        Timing starts, completed;
        bool pending = false;
        FramePacer::Time ready{};
        unsigned polls = 0;
        const auto end = now + 10s;
        while (now < end) {
            const auto plan = pacer.plan(now,true,false,true,1ms,pending);
            if (!plan.due) { check(plan.timed,"lost pending or animation deadline"); now+=plan.remaining; continue; }
            if (!pending) {
                starts.add(now);
                pending = true;
                ready = now+1400us;
            } else if (now >= ready) {
                pending = false;
                completed.add(now);
                pacer.rendered(now,fps,true);
            } else {
                ++polls;
            }
            pacer.servicedPendingWork(now,pending);
            // A duplicate IPC wake before the deadline must not poll again.
            if (pending) check(!pacer.plan(now+100us,true,true,true,{},true).due,
                               "message flood bypassed pending service throttle");
        }
        check(completed.count >= fps*10-2 && completed.count <= fps*10+1,
              "pending completion consumed a full animation deadline");
        const auto nominal=duration<double,std::milli>(FramePacer::period(fps)).count();
        check(starts.gapMinMs+0.001>=nominal-2.0,"pending service started early frame");
        check(completed.gapMaxMs<=nominal+2.1,"pending service introduced frame-period loss");
        check(polls<=starts.count*2,"unexpected busy polling");
    }
    FramePacer pacer;
    FramePacer::Time now{};
    pacer.rendered(now,60,true);
    unsigned polls=0;
    while(now<500ms+FramePacer::Time{}) {
        const auto p=pacer.plan(now,true,false,true,{},true);
        if(p.due){++polls;pacer.servicedPendingWork(now,true);}
        else now+=p.remaining;
    }
    check(polls==500,"500ms fault did not yield between bounded service polls");
    // Draining suspended work leaves no periodic wake. The same operation
    // can resume instantly once a genuine input or settings invalidation arrives.
    pacer.servicedPendingWork(now,false);pacer.reset();
    auto idle=pacer.plan(now+10s,true,false,false,{},false);
    check(!idle.due&&!idle.timed,"pending drain left static idle polling");
    check(pacer.plan(now+10s,true,true,false,{},false).due,"input did not wake idle frame");
    check(pacer.plan(now+10s,true,false,true,{},true).due,"first pending service not immediate");
}

int main() {
    try {
        edges();
        asynchronousFrames();
        completionWake();
        pendingServiceCadence();
        inputRateCap();
        std::cout<<"scenario,fps,frames,shortest_gap_ms,longest_gap_ms,last_ms\n";
        for(unsigned fps:{30,60,120}) {
            auto show=[&](const char* mode,const Timing& t) {
                std::cout<<mode<<','<<fps<<','<<t.count<<','<<std::fixed<<std::setprecision(3)
                         <<t.gapMinMs<<','<<t.gapMaxMs<<','<<t.lastMs<<'\n';
            };
            show("cadence_exact",cadence(fps,false,false));
            show("cadence_250us_jitter",cadence(fps,true,false));
            show("cadence_single_62ms_stall",cadence(fps,true,true));
            show("msgs_1khz_64_or_1ms",messagePressure(fps,2,false));
            show("msgs_25khz_64_only",messagePressure(fps,1,true));
            show("msgs_25khz_64_or_1ms",messagePressure(fps,2,true));
            show("msgs_25khz_unbounded",messagePressure(fps,0,true));
        }
    } catch(const std::exception& e) {
        std::cerr<<e.what()<<'\n';return 1;
    }
}
