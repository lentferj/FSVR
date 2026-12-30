// engine/render.cpp - the sample loop: channels, filter voices, part buses, effects.
#include "engine/synth.h"

#if defined(__linux__) && defined(__x86_64__)
#include <atomic>
#include <cerrno>
#include <sched.h>
#include <semaphore.h>
#include <system_error>
#include <thread>
#include <type_traits>

// Helpers own snapshots of individual channels or whole lane groups. If they miss the handoff,
// the audio thread can render the originals without waiting or touching the helpers' state.
struct Synth::VoiceWorkers {
    static constexpr int maxThreads = 12;   // audio thread included
    static_assert(std::is_trivially_copyable_v<Chan> && std::is_trivially_copyable_v<Voice>);

    struct Worker {
        struct Work {
            int index, lanes, until;
            Chan channel;
            double out[SEG_MAX];
            bool busy[SEG_MAX];
        };
        std::vector<Work> work;
        const fsvr::TgKernels* kernel;
        fsvr::tonegen::Group group;
        Voice voices[4];
        bool fseq[4];
        int count, frames, ctlDecimation, egDecimation;
        uint64_t ctlSerial;
        long long now;
        double gateDb;
        unsigned mxcsr;
        sem_t wake;
        std::atomic<bool> finished{true}, cancelled{false}, stopping{false};
        std::atomic<int> completed{0};
        std::thread thread;

        explicit Worker(int capacity) : work(capacity) {
            if (sem_init(&wake, 0, 0) != 0) throw std::system_error(errno, std::generic_category());
            try {
                thread = std::thread([this] { run(); });
            } catch (...) {
                sem_destroy(&wake);
                throw;
            }
        }

        ~Worker() {
            stopping.store(true, std::memory_order_release);
            sem_post(&wake);
            thread.join();
            sem_destroy(&wake);
        }

        void prepare(const Synth& s, int n, const fsvr::TgKernels* lanes) {
            count = 0;
            kernel = lanes;
            frames = n;
            ctlDecimation = s.ctlDecimation;
            egDecimation = s.egDecimation;
            ctlSerial = s.ctlSerial;
            now = s.now;
            gateDb = s.gateDb;
            mxcsr = _mm_getcsr();
            group.gateDb = gateDb;
            group.ctlDecimation = ctlDecimation;
            group.ctlSerial = ctlSerial;
            group.now = now;
            for (int p = 0; p < 4; ++p) {
                std::memcpy(&voices[p], &s.perf.part[p].voice, sizeof(Voice));
                fseq[p] = s.fseq_on(p);
            }
        }

        bool assign(const Synth& s, const int* channels, int lanes) {
            if (count + lanes > (int)work.size()) return false;
            work[count].lanes = lanes;
            for (int l = 0; l < lanes; ++l) {
                Work& job = work[count++];
                job.index = channels[l];
                std::memcpy(&job.channel, &s.ch[job.index], sizeof(Chan));
            }
            return true;
        }

        void start() {
            completed.store(0, std::memory_order_relaxed);
            cancelled.store(false, std::memory_order_relaxed);
            finished.store(false, std::memory_order_relaxed);
            sem_post(&wake);
        }

        void render(Work* jobs, int lanes) {
            if (kernel) {
                group.lanes = lanes;
                for (int l = 0; l < lanes; ++l) {
                    Work& job = jobs[l];
                    group.chan[l] = &job.channel;
                    group.voice[l] = &voices[job.channel.part];
                    group.fseq[l] = fseq[job.channel.part];
                    group.out[l] = job.out;
                }
                kernel->render_group(group, frames);
            }
            for (int l = 0; l < lanes; ++l) {
                Work& job = jobs[l];
                const bool kept = kernel && group.flipAt[l] < 0;
                std::fill_n(job.busy, frames, kept);
                const int part = job.channel.part;
                job.until = kept ? frames : render_chan_block(job.channel, voices[part], fseq[part], gateDb,
                    ctlDecimation, egDecimation, ctlSerial, now, job.out, job.busy, frames);
            }
        }

        void run() {
            for (;;) {
                int result;
                do { result = sem_wait(&wake); } while (result == -1 && errno == EINTR);
                if (result != 0 || stopping.load(std::memory_order_acquire)) return;
                _mm_setcsr(mxcsr);
                for (int k = 0; k < count && !cancelled.load(std::memory_order_acquire);) {
                    const int lanes = work[k].lanes;
                    render(&work[k], lanes);
                    k += lanes;
                    completed.store(k, std::memory_order_release);
                }
                finished.store(true, std::memory_order_release);
            }
        }
    };

    std::vector<std::unique_ptr<Worker>> workers;
    Worker* active[maxThreads - 1];
    int activeCount = 0;

    // The CPUs this process may run on (its affinity, which a launcher may have narrowed to one socket).
    static int available() {
        cpu_set_t cpus;
        if (sched_getaffinity(0, sizeof(cpus), &cpus) == 0) return CPU_COUNT(&cpus);
        return std::max(1, (int)std::thread::hardware_concurrency());
    }

    // What a request comes to: 0 is the CPUs available less one, kept free for the host and the system (both of
    // two); otherwise the threads asked for, never more than the CPUs available or maxThreads. 1 means no pool.
    static int resolve(int threads) {
        const int cpus = available();
        if (threads == 0) threads = cpus > 2 ? cpus - 1 : cpus;
        return std::clamp(std::min(threads, cpus), 1, maxThreads);
    }

    static int requestedThreads() {
        const char* setting = getenv("FSVR_THREADS");
        if (!setting) return 1;
        char* end;
        const long threads = std::strtol(setting, &end, 10);
        if (*end || threads < 2 || threads > maxThreads) return 1;
        return resolve((int)threads);
    }

    int count() const { return (int)workers.size() + 1; }

    explicit VoiceWorkers(int threads) {
        const int capacity = (MAX_CHAN + threads - 1) / threads + fsvr::tonegen::Group::WMAX - 1;
        for (int i = 1; i < threads; ++i) workers.push_back(std::make_unique<Worker>(capacity));
    }

    void start(const Synth& s, int n, const int* order, int size, const fsvr::TgKernels* kernel, bool* assigned) {
        activeCount = 0;
        // Keep light patches and short MIDI-split segments on fewer cores.
        if (size < 8) return;
        const int width = kernel ? kernel->lanes : 1;
        // The last single channel in grouped mode stays scalar, as on one core.
        const int jobs = kernel ? 1 + (size - 2) / width : size;
        const int limit = std::min({size / 2, size * n / 512, jobs}) - 1;
        for (const auto& worker : workers) {
            if (activeCount >= limit) break;
            if (!worker->finished.load(std::memory_order_acquire)) continue;
            worker->prepare(s, n, kernel);
            active[activeCount++] = worker.get();
        }
        if (!activeCount) return;
        for (int i = 0; i < jobs; ++i) {
            const int worker = i % (activeCount + 1) - 1;
            if (worker < 0) continue;
            const int start = i * width;
            const int lanes = std::min(width, size - start);
            if (active[worker]->assign(s, order + start, lanes))
                for (int l = 0; l < lanes; ++l) assigned[order[start + l]] = true;
        }
        for (int i = 0; i < activeCount; ++i) active[i]->start();
    }

    template <class RenderWork>
    void finish(Synth& s, int n, int* until, bool* busy, const RenderWork& renderWork) {
        for (int i = 0; i < activeCount; ++i) {
            Worker& worker = *active[i];
            worker.cancelled.store(true, std::memory_order_release);
            // While the caller finishes work from this helper, the other helpers can still finish theirs.
            const int ready = worker.completed.load(std::memory_order_acquire);
            for (int k = 0; k < ready; ++k) {
                const auto& job = worker.work[k];
                const int c = job.index;
                std::memcpy(&s.ch[c], &job.channel, sizeof(Chan));
                until[c] = job.until;
                std::copy_n(job.out, job.until, s.chanOut[c]);
                for (int t = 0; t < n; ++t) busy[t] |= job.busy[t];
            }
            for (int k = ready; k < worker.count;) {
                int channels[fsvr::tonegen::Group::WMAX];
                const int lanes = worker.work[k].lanes;
                for (int l = 0; l < lanes; ++l) channels[l] = worker.work[k + l].index;
                renderWork(channels, lanes);
                k += lanes;
            }
        }
    }
};
#endif

Synth::Synth() {
    init_perf(perf);
    init_system();
    for (int c = 0; c < NCHAN; c++) seed_unvoiced(ch[c], c);
    fx_load((uint8_t*)&perf);
    if (const char* r = getenv("FSVR_RENDER")) serialOnly = !strcmp(r, "serial");
#if defined(__linux__) && defined(__x86_64__)
    if (const int threads = VoiceWorkers::requestedThreads(); !serialOnly && threads > 1) {
        try { voiceWorkers = std::make_unique<VoiceWorkers>(threads); } catch (const std::system_error&) {}
    }
#endif
}

Synth::~Synth() = default;

// Ours: the pool is built and the old one joined outside the engine's lock, so the audio thread waits only for a
// pointer swap. Each helper works on its own snapshots, so one still finishing a cancelled item when its pool goes
// touches nothing the engine reads. The output is the same at every count.
void Synth::set_threads(int threads) {
#if defined(__linux__) && defined(__x86_64__)
    const int want = serialOnly ? 1 : VoiceWorkers::resolve(threads < 0 ? 1 : threads);
    if (this->threads() == want) return;
    std::unique_ptr<VoiceWorkers> pool;
    if (want > 1) {
        try { pool = std::make_unique<VoiceWorkers>(want); } catch (const std::system_error&) { return; }
    }
    {
        std::lock_guard<std::mutex> lk(mtx);
        std::swap(voiceWorkers, pool);
    }
#else
    (void)threads;
#endif
}

int Synth::threads() const {
#if defined(__linux__) && defined(__x86_64__)
    std::lock_guard<std::mutex> lk(mtx);
    return voiceWorkers ? voiceWorkers->count() : 1;
#else
    return 1;
#endif
}

int Synth::available_cores() {
#if defined(__linux__) && defined(__x86_64__)
    return VoiceWorkers::available();
#else
    return 0;
#endif
}

int Synth::auto_threads() {
#if defined(__linux__) && defined(__x86_64__)
    return VoiceWorkers::resolve(0);
#else
    return 1;
#endif
}

void Synth::render(float* outL, float* outR, int frames) {
    std::lock_guard<std::mutex> lk(mtx);
    const tuning::NoDenormals flush;
    ctlSerial++;                               // MIDI and edits land between render calls
    fx_sync();
    filter_latch();
    for (int p = 0; p < 4; p++) if (fltSw >> p & 1) filter_sync(p);
    // Part routing: a part with its insertion switch on feeds the insertion bus only, any other the dry bus and both sends.
    Sends s;
    for (int p = 0; p < 4; p++) {
        const uint8_t* q = perf.part[p].p;
        s.ins[p] = (q[0x14] & 1) != 0;
        s.dry[p] = sendlvl(q[0x11]);
        s.var[p] = sendlvl(q[0x12]); s.rev[p] = sendlvl(q[0x13]);
    }
    sense_tick(frames / (double)SR);
    // Ours: the loop runs in segments, a tick to the next, every channel over the whole segment and then the mix a
    // sample at a time (render_segment). Nothing a channel's sample reads moves between ticks but what its own
    // samples before it wrote, so a segment's samples are the serial loop's to the bit; the self check holds the two
    // together. The serial loop takes over while the engine sleeps, when sleep could begin inside this call, and
    // under FSVR_RENDER=serial.
    if (serialOnly || asleep || quiet + frames >= SR) { render_serial(outL, outR, frames, s); return; }
    for (int i = 0; i < frames;) {
        tickAcc += TICK_HZ / SR; while (tickAcc >= 1) { tickAcc -= 1; tick(); }
        int n = 1;                             // to the next tick, the accumulator stepped as the serial loop steps it
        while (i + n < frames && n < SEG_MAX && tickAcc + TICK_HZ / SR < 1) { tickAcc += TICK_HZ / SR; n++; }
        render_segment(outL + i, outR + i, n, s);
        i += n;
    }
}

// A segment: every active channel over its n samples into chanOut, then the samples one by one. The channels that
// sound go through the lane kernel W at a time, those of one part together so a group's lanes share a voice; a
// lane that goes silent or inactive before the end is put back and rendered the scalar way, as is every channel
// the kernel does not take (a silent one counting down, and all of them on the Fast steps).
void Synth::render_segment(float* outL, float* outR, int n, const Sends& s) {
    const int nf = flt_banks() * FILTER_CHANNELS;
    bool busy[SEG_MAX] = {};
    int until[MAX_CHAN] = {};                  // the sample a channel rendered up to; 0 for one that was not active
    bool done[MAX_CHAN] = {};
    const auto* kernel = egDecimation == 1 ? &fsvr::tg_kernels() : nullptr;
#if defined(__linux__) && defined(__x86_64__)
    auto* helpers = voiceWorkers.get();
#else
    constexpr bool helpers = false;
#endif
    int order[MAX_CHAN], count = 0;
    if (kernel || helpers) {
        for (int p = 0; p < 4; p++)
            for (int c = 0; c < nchan; c++)
                if (ch[c].active && !ch[c].silent && ch[c].part == p) order[count++] = c;
    }
    auto renderChannel = [&](int c) {
        Chan& C = ch[c];
        until[c] = C.active ? render_chan_block(C, perf.part[C.part].voice, fseq_on(C.part), gateDb, ctlDecimation, egDecimation, ctlSerial, now, chanOut[c], busy, n) : 0;
    };
    bool groupSounded = false;
    auto renderWork = [&](const int* channels, int lanes) {
        if (!kernel) { renderChannel(channels[0]); return; }
        group.lanes = lanes;
        for (int l = 0; l < lanes; ++l) {
            const int c = channels[l];
            group.chan[l] = &ch[c];
            group.voice[l] = &perf.part[ch[c].part].voice;
            group.fseq[l] = fseq_on(ch[c].part);
            group.out[l] = chanOut[c];
        }
        group.gateDb = gateDb; group.ctlDecimation = ctlDecimation; group.ctlSerial = ctlSerial; group.now = now;
        kernel->render_group(group, n);
        for (int l = 0; l < lanes; ++l) {
            const int c = channels[l];
            if (group.flipAt[l] < 0) { until[c] = n; groupSounded = true; }
            else renderChannel(c);
            done[c] = true;
        }
    };
#if defined(__linux__) && defined(__x86_64__)
    if (helpers) helpers->start(*this, n, order, count, kernel, done);
#endif
    if (kernel) {
        for (int i = 0; i + 1 < count; i += kernel->lanes)
            if (!done[order[i]]) renderWork(order + i, std::min(kernel->lanes, count - i));
    }
    for (int c = 0; c < nchan; c++) if (!done[c]) renderChannel(c);
#if defined(__linux__) && defined(__x86_64__)
    if (helpers) helpers->finish(*this, n, until, busy, renderWork);
#endif
    if (groupSounded) std::fill_n(busy, n, true);
    // The channels that rendered, in channel order, so the sums below are the serial loop's to the bit and a sample
    // does not walk the channels that did not.
    int live[MAX_CHAN], nlive = 0;
    for (int c = 0; c < nchan; c++) if (until[c] > 0) live[nlive++] = c;
    for (int t = 0; t < n; t++) {
        double pl[4] = {}, pr[4] = {}, v[MAX_CHAN];
        std::fill(v, v + nf, 0.0);             // the filter banks' slots; nothing reads past them
        for (int k = 0; k < nlive; k++) {
            const int c = live[k];
            if (t >= until[c]) continue;
            const Chan& C = ch[c];
            const double m = chanOut[c][t];
            if (c < nf && (C.filtered || !fltWide)) v[c] = m; else { pl[C.part] += m * C.panL; pr[C.part] += m * C.panR; }
        }
        mix_sample(outL, outR, t, v, pl, pr, busy[t], s);
    }
    now += n;
}

// The reference: a sample at a time throughout.
void Synth::render_serial(float* outL, float* outR, int frames, const Sends& s) {
    // Ours: an engine with nothing to play sleeps. Once no channel has been active and the output has held one value for a second, which is every reverb tail and filter ring-down gone under the DAC's last step, each block computes its first sample in full and repeats it for the rest, and wakes the moment that sample moves or a channel starts. An idle instance was 12 % of a desktop core (A001 Zap!, A020 Vox Morph), the effect section and the filter chip running on silence; asleep it is 1/256 of that. The FS1R runs its chips regardless. What sleeping changes is invisible at the output: the effect LFOs and the filter's modulators advance one sample a block rather than a block, so they come back at another phase.
    bool skipping = false;
    for (int i = 0; i < frames; i++, now++) {
        if (asleep && i > 0) {
            // The rest of the block repeats the held sample, from wherever in it the engine fell asleep. A silent
            // channel's last envelopes still count down over those samples to the one the allocator frees it on.
            if (!skipping) { skipping = true; for (auto& c : chans()) if (c.active && c.silent && (c.freezeLeft -= frames - i) <= 0) c.active = false; }
            outL[i] = lastL; outR[i] = lastR; continue;
        }
        bool any = false;
        tickAcc += TICK_HZ / SR; while (tickAcc >= 1) { tickAcc -= 1; tick(); }
        // The channels, each panned onto its part's pair. While a part has its filter on the first sixteen
        // pass through the filter chip first, sounding or not, so that a filter rings out after its note.
        // With fltWide the other sixteen have filter voices too, and a channel of an unfiltered part goes straight on.
        const int nf = flt_banks() * FILTER_CHANNELS;
        double pl[4] = {}, pr[4] = {}, v[MAX_CHAN];
        std::fill(v, v + nf, 0.0);
        for (int n = 0; n < nchan; n++) {
            Chan& c = ch[n];
            if (!c.active) continue;
            if (!c.silent || c.freezeLeft < 0) any = true;   // a silent channel counting down plays nothing more
            const bool steps = !c.silent;
            const double m = render_chan(c, perf.part[c.part].voice, fseq_on(c.part), gateDb, ctlDecimation, egDecimation, ctlSerial);
            if (steps) c.ran = now + 1;
            if (n < nf && (c.filtered || !fltWide)) v[n] = m; else { pl[c.part] += m * c.panL; pr[c.part] += m * c.panR; }
        }
        mix_sample(outL, outR, i, v, pl, pr, any, s);
    }
}

// One sample from the channels on: the filter chip over v, the filtered channels panned, the four buses, the
// effects, the output, and whether the engine may sleep.
void Synth::mix_sample(float* outL, float* outR, int i, double v[MAX_CHAN], double pl[4], double pr[4], bool any, const Sends& s) {
    const int nf = flt_banks() * FILTER_CHANNELS;
    flt.run(flt_banks(), v);
    for (int n = 0; n < nf; n++) { pl[ch[n].part] += v[n] * ch[n].panL; pr[ch[n].part] += v[n] * ch[n].panR; }
    for (int p = 0; p < 4; p++) partPeak[p] = std::max(partPeak[p], (float)std::max(std::fabs(pl[p]), std::fabs(pr[p])));
    // Four stereo buses into the effects: dry, insertion, variation send, reverb send.
    double bus[8] = {}, l, r;
    for (int p = 0; p < 4; p++) {
        if (s.ins[p]) { bus[2] += pl[p]; bus[3] += pr[p]; continue; }
        bus[0] += pl[p] * s.dry[p]; bus[1] += pr[p] * s.dry[p];
        bus[4] += pl[p] * s.var[p]; bus[5] += pr[p] * s.var[p];
        bus[6] += pl[p] * s.rev[p]; bus[7] += pr[p] * s.rev[p];
    }
    fx_sample(bus, l, r);
    // Ours: whatever happens upstream, the host never gets a NaN. gain stands in for the analogue volume
    // pot, after the DAC.
    if (!std::isfinite(l) || !std::isfinite(r)) l = r = 0.0;
    outL[i] = (float)(l * gain); outR[i] = (float)(r * gain);
    const bool held = outL[i] == lastL && outR[i] == lastR;
    lastL = outL[i]; lastR = outR[i];
    if (any || !held) { quiet = 0; asleep = false; } else if (++quiet >= SR) asleep = true;
}

// The effect section and its twin with No Effects (fxDry), each loaded and kept up with the performance.
void Synth::fx_load(const uint8_t* common) {
    uint8_t c[fsvr::vop3host::COMMON_BYTES];
    std::memcpy(c, common, sizeof c);
    Effects::noEffects(c);
    fx.load(common);
    fxDry.load(c);
    if (fxDryOn) fx.fade = 0; else fxDry.fade = 0;   // the side not playing fades in by the switch, not by the load
}

void Synth::fx_sync() {
    fx.sync((uint8_t*)&perf);
    uint8_t c[fsvr::vop3host::COMMON_BYTES];
    std::memcpy(c, &perf, sizeof c);
    Effects::noEffects(c);
    fxDry.sync(c);
}

// Ours: one sample of whichever side plays, and both across a switch. The side coming in takes over: the twin
// from the section's registers, so its DC blockers and EQ carry on, and the section as a load of the performance
// starts it, from silence, since what it held is from before the bypass. Either way it takes the bus words the
// other wrote last sample, which its first pass reads: words left from before the bypass were an impulse into the
// effects.
void Synth::fx_sample(const double bus[8], double& l, double& r) {
    if (fxSwap == 0 && fxDryOn != fxBypass) {
        fxDryOn = fxBypass;
        fxSwap = Effects::FADE_SAMPLES;
        if (fxDryOn) {
            std::copy(fx.state.r, fx.state.r + 128, fxDry.state.r);
            std::copy(fx.state.m, fx.state.m + 64, fxDry.state.m);
            std::copy(fx.state.in[0], fx.state.in[0] + 16, fxDry.state.in[0]);
            fxDry.fade = 0;
        } else {
            std::copy(fxDry.state.in[0], fxDry.state.in[0] + 16, fx.state.in[0]);   // before the load, whose clear programs read them
            fx.load((const uint8_t*)&perf);
            fx.fade = 0;
        }
    }
    if (fxSwap == 0) {
        if (fxDryOn) fxDry.runDry(bus, l, r); else fx.run(bus, l, r);
        return;
    }
    double wl, wr, dl, dr;
    fx.run(bus, wl, wr);
    fxDry.runDry(bus, dl, dr);
    const double g = 0.5 - 0.5 * std::cos(3.14159265358979323846 * (Effects::FADE_SAMPLES - --fxSwap) / Effects::FADE_SAMPLES);
    const double dry = fxDryOn ? g : 1 - g;      // the twin's share
    l = wl + (dl - wl) * dry;
    r = wr + (dr - wr) * dry;
}
