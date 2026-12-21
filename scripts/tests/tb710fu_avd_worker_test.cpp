// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-only doubles for IOKit, the media sink and the notification port.
// Exercise the production queue, bindings and dispatcher on a real thread.
// All user addresses below belong to fixed local fixtures.
#include "AvdFrames.h"
#include "AvdCreate.h"
#include "AvdDispatch.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
#include <cstdlib>
#include <atomic>
using namespace std;
using io_user_reference_t = uint64_t;
using OSAsyncReference64 = uint64_t[8];
using IOReturn = int;
enum {
    kIOReturnSuccess,
    kIOReturnUnsupported,
    kIOReturnNoMemory,
    kIOReturnBadArgument,
    kIOReturnNotReady,
    kIOReturnBusy,
    kIOReturnNoSpace,
    kIOReturnIOError,
    kIOUserNotifyOptionCanDrop,
    kIOMemoryIncoherentIOFlush,
    kernel_task,
    kIOMapAnywhere,
    TypeOutputMplane,
    TypeCaptureMplane,
    IocStreamon,
    MediaEvtEvent,
    EventSourceChange,
    EventEos,
    MediaEvtDqbuf,
    BufFlagLast = 64,
    BufFlagError = 128,
    DecCmdStop,
    OutputBuffers = 4
};
struct IOExternalMethodArguments {
    uint32_t selector = 8;
    uint64_t asyncWakePort = 77;
    uint64_t refs[8] = {77};
    uint64_t *asyncReference = refs;
    uint32_t asyncReferenceCount = 8, scalarInputCount = 0, scalarOutputCount = 0;
    uint8_t in[16] = {1}, out[4] = {};
    void *structureInputDescriptor = nullptr, *structureOutputDescriptor = nullptr;
    void *structureInput = in, *structureOutput = out;
    uint32_t structureInputSize = 16, structureOutputSize = 4;
};
int failures = 0;
int sends = 0, releases = 0, sendErr = 0;
atomic<int> flushes{0};
uint64_t lastSeq;
int clients = 0;
int holderRefs = 0, portRefs = 0, imported = 0, shareMode = 0;
struct IOUserClient {
    bool holder = false;
    bool closed = false;
    void clientClose() {
        assert(!closed);
        closed = true;
    }
    void release() {
        if (holder) {
            assert(!closed && holderRefs == 1);
            --holderRefs;
            delete this;
            return;
        }
        assert(closed && clients > 0);
        --clients;
        delete this;
    }
    static void setAsyncReference64(uint64_t *r, uint64_t port, uint64_t cb, uint64_t ctx) {
        assert(port == 77);
        r[1] = cb;
        r[2] = ctx;
    }
    static int sendAsyncResult64WithOptions(uint64_t *r, int result, uint64_t *a, int n, int flags) {
        assert(r[0] == 77 && r[1] == 1 && r[2] == 3 && !result && n == 6 && flags == kIOUserNotifyOptionCanDrop &&
               (a[2] || flushes >= 2));
        assert(!a[0] && a[3] == (a[1] & 15) && (!a[2] || a[2] == 315) && !a[4] && !a[5]);
        if (a[2])
            ++failures;
        lastSeq = a[1];
        ++sends;
        if (!a[2]) flushes -= 2;
        return sendErr;
    }
    static int releaseAsyncReference64(uint64_t *r) {
        assert(*r == 77);
        ++releases;
        return 0;
    }
};
struct IOMemoryDescriptor;
IOMemoryDescriptor *expected = nullptr;
uint8_t *lookupReply = nullptr;
struct IOMemoryDescriptor {
    static IOMemoryDescriptor *withAddressRange(uint64_t address, uint64_t size, int, int owner) {
        assert(owner == 21 && address == 0x20000 && size == expected->getLength());
        expected->retain();
        return expected;
    }
    vector<uint8_t> data;
    int refs = 1;
    bool wired = false;
    bool tileCanvas = false;
    unsigned spans = 0;
    uint64_t getLength() { return data.size(); }
    int prepare() {
        assert(!wired);
        wired = true;
        return 0;
    }
    int complete() {
        assert(wired);
        wired = false;
        return 0;
    }
    int performOperation(int op, int offset, uint64_t len) {
        assert(op == kIOMemoryIncoherentIOFlush);
        if (tileCanvas) {
            assert(wired && offset >= 0 && len && offset + len <= data.size());
            assert(len < data.size() && (offset % 1024) == 0);
            if (++spans % 2) return 0;
        } else assert(!offset && len == data.size());
        ++flushes;
        return 0;
    }
    void retain() { ++refs; }
    void release() { assert(--refs > 0); }
    auto createMappingInTask(int, int, int) {
        assert(wired);
        retain();
        return this;
    }
    uintptr_t getVirtualAddress() { return (uintptr_t)data.data(); }
};
#define OSSafeReleaseNULL(m)                                                                                         \
    do {                                                                                                             \
        if (m)                                                                                                       \
            (m)->release();                                                                                          \
        (m) = nullptr;                                                                                               \
    } while (0)
using task_t = int;
using IOOptionBits = unsigned;
constexpr int kIODirectionInOut = 3, kIOMemoryKernelUserShared = 32;
int current_task() { return 21; }
using IOMemoryMap = IOMemoryDescriptor;
int active = 0, allocLimit = 4;
struct IOBufferMemoryDescriptor : IOMemoryDescriptor {
    void *getBytesNoCopy() { return data.data(); }
    void release() {
        assert(refs == 1);
        --active;
        delete this;
    }
    static IOBufferMemoryDescriptor *inTaskWithOptions(int task, unsigned opt, unsigned bytes, int align) {
        assert(task == kernel_task && opt == 35 && !(bytes % align));
        if (active == allocLimit)
            return nullptr;
        auto *p = new IOBufferMemoryDescriptor();
        p->data.resize(bytes, 0xee);
        p->wired = true;
        ++active;
        return p;
    }
};
struct Mapped {
    bool queued = false;
    uint64_t length;
    uint8_t *bytes;
    IOMemoryDescriptor buffer0, *buffer = &buffer0;
    void alloc(unsigned n) {
        length = n;
        buffer->data.resize(n);
        bytes = buffer->data.data();
    }
};
struct V4l2Buffer {
    int type, index;
    int64_t sec;
    struct {
        unsigned bytesused;
    } plane;
};
struct Event {
    unsigned kind, type, index = 0, bytesused = 0, flags = 0;
    int64_t sec = 0;
};
#include <condition_variable>
#include <thread>
#include <chrono>
struct IOLock {
    mutex lock;
    condition_variable wake;
};
struct Session {
    uint32_t width, height, nalLength, parameterSetsSize, device, v4l2, captureCount = 0, captureStride,
                                                                        captureHeight;
    bool open = false, decodeOrder = false, outputStreaming = false, captureStreaming = false, captureP010 = false,
         eventOverflow = false;
    unsigned eventHead = 0, eventTail = 0;
    Event events[64];
    Mapped output[4], capture[3];
    uint8_t parameterSets[4096];
    IOLock *lock = nullptr;
    void push(Event e) { events[eventHead++ % 64] = e; }
};

IOLock *IOLockAlloc() { return new IOLock(); }
void IOLockFree(IOLock *p) { delete p; }
void IOLockLock(IOLock *p) { p->lock.lock(); }
void IOLockUnlock(IOLock *p) { p->lock.unlock(); }
void IOLockSleepDeadline(IOLock *p, void *, uint64_t ms, int) {
    unique_lock<mutex> g(p->lock, adopt_lock);
    p->wake.wait_for(g, chrono::milliseconds(ms));
    g.release();
}
void IOLockSleep(IOLock *p, void *, int) {
    unique_lock<mutex> g(p->lock, adopt_lock);
    p->wake.wait(g);
    g.release();
}
void IOLockWakeup(IOLock *p, void *, bool) { p->wake.notify_all(); }
void clock_interval_to_deadline(unsigned ms, int, uint64_t *t) { *t = ms; }
enum { KERN_SUCCESS, THREAD_UNINT, kMillisecondScale, kIOReturnNotPermitted = 40, kIOReturnNoResources };
using thread_t = int;
using wait_result_t = int;
thread worker;
vector<thread> copyThreads;
int threadLimit = -1;
bool failStart = false;
int kernel_thread_start(void (*fn)(void *, int), void *p, thread_t *t) {
    if (failStart)
        return -1;
    *t = 1;
    if (threadLimit < 0) worker = thread(fn, p, 0);
    else {
        if (!threadLimit) return -1;
        --threadLimit;
        copyThreads.emplace_back(fn, p, 0);
    }
    return 0;
}
int iris_start_copy_thread(void (*fn)(void *, int), void *p, thread_t *t) {
    return kernel_thread_start(fn, p, t);
}
void thread_deallocate(int) {}
void thread_terminate(int) {}
int current_thread() { return 1; }
void *IOMalloc(unsigned n) { return malloc(n); }
void IOFree(void *p, unsigned) { free(p); }
int copyin(uint64_t a, void *dst, unsigned n) {
    if (a < 0x10000)
        return -1;
    memcpy(dst, (void *)a, n);
    return 0;
}
void closeDevice(Session *s) { s->open = false; }
bool ensureSessionTable() { return true; }
unsigned decoderDevice() { return 0; }
int iris_media_open(unsigned d, uint32_t *i) {
    *i = 1;
    return d;
}
auto cc(const char *v) { return v[0]; }
bool registerSession(Session *s) { return s->open; }
bool decodableSize(Session *s, int) { return s->width >= 96 && s->height >= 96; }
int prepareDecoderOutput(Session *s, int) {
    for (auto &b : s->output)
        b.alloc(4096);
    s->decodeOrder = true;
    return 0;
}
int ioctl(Session *s, int op, void *, unsigned, int) {
    assert(s->decodeOrder && op == IocStreamon);
    return 0;
}
V4l2Buffer submitted{};
int queueBuffer(Session *s, V4l2Buffer b, Mapped &m) {
    assert(!m.queued && s->outputStreaming && b.plane.bytesused <= m.length);
    submitted = b;
    return 0;
}
bool setUpCapture(Session *s, bool direct) {
    assert(!direct);
    s->captureCount = 2;
    s->captureStride = s->width;
    s->captureHeight = s->height;
    for (auto &c : s->capture) {
        c.alloc(s->width * s->height * 3 / 2);
        c.queued = true;
    }
    s->captureStreaming = true;
    return true;
}
void requeueCapture(Session *s, unsigned i) {
    assert(!s->capture[i].queued);
    s->capture[i].queued = true;
}
int decoderCommand(Session *s, int cmd) {
    assert(s->captureStreaming);
    IOLockLock(s->lock);
    s->push({MediaEvtDqbuf, TypeCaptureMplane, 0, 0, BufFlagLast, 0});
    s->push({MediaEvtEvent, EventEos});
    IOLockUnlock(s->lock);
    return (!s->outputStreaming || cmd != DecCmdStop);
}

#include "AvdQueue.h"
uint64_t now = 1;
uint64_t mach_absolute_time() { return now; }
void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *out) { *out = ns; }
#include "AvdQueue.inc"
constexpr unsigned LockResultBytes = 0xc68, SurfaceLookup = 4, SurfaceLookupFromPort = 0x22, SurfaceCreatePort = 0x23;
using mach_port_name_t = unsigned;
int proc_selfpid() { return 55; }
int get_task_ipcspace(int owner) { assert(owner == 21); return 45; }
void mach_port_deallocate(int space, unsigned port) {
    assert(portRefs == 1 && space == 45 && port == 47);
    --portRefs;
}
IOUserClient *processSurfaceClient(int pid) {
    assert(pid == 55 && !holderRefs && shareMode);
    if (shareMode == 1) return nullptr;
    ++holderRefs;
    auto *holder = new IOUserClient();
    holder->holder = true;
    return holder;
}
IOUserClient *openSurfaceClient(int owner) {
    assert(owner == 21);
    ++clients;
    return new IOUserClient();
}
int surfaceMethod(IOUserClient *c, unsigned selector, const uint64_t *id, int count, uint64_t *port, int outputs, void *data,
                  unsigned size) {
    assert(!c->closed);
    if (selector == SurfaceCreatePort) {
        assert(c->holder && count == 2 && *id == 7 && !id[1] && outputs == 1 && !size && !portRefs);
        if (shareMode == 2) return kIOReturnNotPermitted;
        ++portRefs;
        *port = 47;
        return 0;
    }
    assert(!c->holder && count == 1 && size == LockResultBytes);
    if (selector == SurfaceLookupFromPort) {
        assert(portRefs == 1 && *id == 47);
        if (shareMode == 3) return kIOReturnNotPermitted;
        ++imported;
    } else {
        assert(selector == SurfaceLookup && *id == lookupReply[0x18]);
        if (shareMode == 5) return kIOReturnBadArgument;
        if (shareMode) return kIOReturnNotPermitted;
    }
    memcpy(data, lookupReply, size);
    return 0;
}
#include "IrisSurfacePort.inc"
void *IOMallocZero(unsigned n) { return calloc(1, n); }
#include "AvdSurface.inc"
static bool claimGridTrial() { assert(false && "ineligible session claimed the grid trial"); return false; }
#include "AvdDispatch.inc"
static void checkCopies(int limit, bool cancel) {
    using namespace avd26;
    Queue queue{};
    auto &s = queue.session;
    s.lock = IOLockAlloc();
    s.width = 1280;
    s.height = 720;
    s.captureHeight = 720;
    s.captureStride = 1280;
    s.captureStreaming = true;
    s.captureCount = 3;
    queue.ref[0] = 77; queue.ref[1] = 1; queue.ref[2] = 3;
    queue.draining = true;
    const uint32_t bytes = 1280*720*3/2;
    IOMemoryDescriptor dst[3];
    for (unsigned i=0; i<3; ++i) {
        s.capture[i].alloc(bytes);
        s.capture[i].queued = true;
        memset(s.capture[i].bytes, i+7, bytes);
        dst[i].data.resize(bytes);
        dst[i].retain();
        Submission sub{};
        sub.sequence = 15+i;
        sub.selected = sub.alternate = i+1;
        SurfaceRecord rec{};
        rec.key = rec.surfaceId = i+1;
        const auto tag = queue.frames.reserve(sub,rec);
        assert(tag);
        queue.targets[sub.slot()] = {&dst[i], {bytes,{0,1280,720},{1280*720,1280,360},false}};
        s.push({MediaEvtDqbuf,TypeCaptureMplane,i,bytes,i == 2 ? 64u : 0u,tag});
    }
    s.push({MediaEvtEvent,EventEos});
    threadLimit = limit;
    startCopies(&queue);
    assert(queue.copiers == unsigned(limit));
    int sent = 0;
    for (;;) {
        const auto step = pump(&queue);
        assert(step != Step::Failed);
        if (cancel || step == Step::Drained) break;
        if (step == Step::Delivered) {
            assert(lastSeq == unsigned(15+sent));
            assert(dst[sent].data.back() == 7+sent);
            ++sent;
        }
        if (step == Step::Idle) this_thread::yield();
    }
    stopCopies(&queue);
    for (auto &t : copyThreads) t.join();
    copyThreads.clear();
    if (!cancel) assert(sent == 3 && queue.frames.idle() && !queue.pending && !s.capture[2].queued);
    for (auto &target : queue.targets) releaseTarget(target);
    for (auto &d : dst) assert(d.refs == 1 && !d.wired);
    IOLockFree(s.lock);
    threadLimit = -1;
    sends = 0;
    flushes = 0;
}
static void checkGridQueue(bool early) {
    using namespace avd26;
    Queue q{};
    q.hevc = q.tiles = true;
    q.ref[0] = 77; q.ref[1] = 1; q.ref[2] = 3;
    auto &s = q.session;
    s.lock = IOLockAlloc();
    s.width = s.height = 1024;
    s.nalLength = 4;
    s.parameterSetsSize = 0;
    s.open = s.outputStreaming = true;
    assert(!prepareDecoderOutput(&s,0) && setUpCapture(&s,false));
    startCopies(&q);
    assert(!q.copiers);
    assert(q.regions.ring.allocate(CreateStorage::ringSize) && q.regions.ring.publish(21));
    auto *ring = static_cast<uint8_t *>(q.regions.ring.memory->getBytesNoCopy());
    auto put = [](uint8_t *p, uint32_t v) { memcpy(p,&v,4); };
    constexpr unsigned width = 5*1024, yBytes = width*1024;
    IOMemoryDescriptor dst;
    dst.data.resize(yBytes*3/2,0xee);
    dst.tileCanvas = true;
    uint8_t lookup[0xc68] = {}, map[48] = {}, cmd[2888] = {};
    put(lookup+0x18,7); put(lookup+0x20,dst.data.size());
    put(lookup+0x48,0x34323076); put(lookup+0x58,2);
    put(lookup+0x88,width); put(lookup+0x90,1024); put(lookup+0xa8,width);
    put(lookup+0x120,width/2); put(lookup+0x128,512);
    put(lookup+0x138,yBytes); put(lookup+0x140,width);
    uint8_t nal[] = {0,0,0,3,0x26,1,0x80};
    put(map,UINT32_MAX); put(map+32,sizeof nal);
    CodedBuffer coded;
    assert(coded.bindPrefix({map,sizeof map},{cmd+16,176},{nal,sizeof nal}));
    put(cmd+0x160,sizeof nal); put(cmd+0x128,7); put(cmd+0x154,7);
    SurfaceRecord rec{};
    rec.surfaceId=rec.key=7;
    const auto send = [&] {
        return queueSample(&q,{cmd,sizeof cmd},coded,rec,{lookup,sizeof lookup},&dst);
    };
    sends=sendErr=failures=0;
    flushes=0;
    for (unsigned i=0;i<5;++i) {
        put(cmd+0x12c,i);
        put(ring+CreateStorage::slotSize*i+0xe38,1024*i);
        assert(!send());
    }
    assert(q.waiting.count==1 && q.targets[4].staged && dst.refs==6);
    nal[6]=0;
    put(cmd+0x12c,5);
    assert(send()==kIOReturnBusy && q.waiting.count==1); // origin (0,0) is still held
    const auto writtenBefore = activity.tileWriteBytes, flushedBefore = activity.tileFlushBytes;
    const auto offsetsBefore = activity.tileOffsets;
    if (early) {
        s.push({MediaEvtDqbuf,TypeCaptureMplane,0,1024*1024*3/2,0,5});
        assert(pump(&q)==Step::Failed && !sends && !dst.spans);
        assert(activity.tileWriteBytes == writtenBefore && activity.tileFlushBytes == flushedBefore);
        failPending(&q);
        assert(failures==5 && !q.targets[4].staged);
    } else {
        assert(drain(&q) && s.eventHead==s.eventTail);
        s.push({MediaEvtDqbuf,TypeOutputMplane,0});
        for (int i=1;i<=5;i++) s.push({MediaEvtDqbuf,TypeCaptureMplane,0,1024*1024*3/2,0,i});
        assert(pump(&q)==Step::Progress && !q.waiting.count && submitted.sec==5);
        assert(s.output[0].bytes[6]==0x80 && !q.targets[4].staged);
        for (unsigned i=0;i<5;i++) {
            memset(s.capture[0].bytes, i+1, s.capture[0].length);
            assert(pump(&q)==Step::Delivered && lastSeq==i);
            assert(dst.data[i*1024]==i+1 && dst.data[yBytes+i*1024]==i+1);
        }
        assert(pump(&q)==Step::Progress && pump(&q)==Step::Drained);
        assert(!failures && dst.spans==10 && !flushes);
        assert(activity.tileWriteBytes - writtenBefore == uint64_t(yBytes)*3/2);
        assert(activity.tileFlushBytes - flushedBefore == 5ull*(width*(1023+511)+2*1024));
        assert(activity.tileOffsets - offsetsBefore == 4);
    }
    assert(sends==5 && dst.refs==1 && !dst.wired && q.frames.idle());
    IOLockFree(s.lock);
}

int main() {
    using namespace avd26;
    for (int n=0; n<=3; ++n) {
        checkCopies(n, false);
        checkCopies(n, true);
    }
    // Four full runs plus the synchronous first frame without helpers.
    assert(activity.delivered == 13);
    activity = {};
    UserParserProfile profile = irisParser;
    auto put = [](uint8_t *p, uint32_t v) { memcpy(p, &v, 4); };
    uint8_t lookup[0xc68] = {};
    put(lookup, 0x20000);
    put(lookup + 0x18, 7);
    put(lookup + 0x20, 18432);
    put(lookup + 0x48, 0x34323076);
    put(lookup + 0x58, 2);
    put(lookup + 0x88, 128);
    put(lookup + 0x90, 96);
    put(lookup + 0xa8, 128);
    put(lookup + 0xb0, 12288);
    put(lookup + 0x120, 64);
    put(lookup + 0x128, 48);
    put(lookup + 0x138, 12288);
    put(lookup + 0x140, 128);
    put(lookup + 0x148, 6144);
    lookupReply = lookup;
    IOMemoryDescriptor surface;
    surface.data.resize(18432);
    expected = &surface;
    assert(!connectStream(22, profile));
    // Exercise thread start failure, empty EOS, cancellation with a pending
    // surface, port failure, normal completion and terminal CAPTURE failure.
    for (unsigned it = 0; it <= 600; ++it) {
        auto *c = connectStream(21, profile);
        assert(c);
        IOExternalMethodArguments a;
        a.in[8] = 3;
        uint8_t out[3528] = {}, zero[4] = {};
        auto call = [&](Method m, uint8_t *in) {
            IOExternalMethodArguments b;
            b.selector = uint32_t(m);
            b.structureInput = in;
            b.structureInputSize = shape(m).inputBytes;
            b.structureOutput = out;
            b.structureOutputSize = shape(m).outputBytes;
            b.asyncReferenceCount = 0;
            b.asyncWakePort = 0;
            return dispatch(c, b);
        };
        assert(!call(Method::DeviceType, zero) && word(out) == 0x1a);
        assert(call(Method::CryptSession, zero) == kIOReturnUnsupported);
        a.structureInputDescriptor = &a;
        assert(dispatch(c, a) == kIOReturnBadArgument);
        a.structureInputDescriptor = nullptr;
        assert(!dispatch(c, a) && dispatch(c, a) == kIOReturnNotReady);
        uint8_t params[] = {0,0,0,8,0x67,66,0,30,0xf4,0x10,0x6c,0x80,0,0,0,2,0x68,0x80};
        uint8_t sample[5] = {0, 0, 0, 1, 0x65};
        uint8_t req[464] = {128, 0, 0, 0, 96, 0, 0, 0, sizeof params, 0, 0, 4, 4};
        req[0x11c] = 6;
        req[0x15c] = 1;
        uintptr_t ptr = (uintptr_t)params;
        memcpy(req + 0x148, &ptr, 8);
        failStart = it % 6 == 0;
        req[4] = 112;
        assert(call(Method::Create, req) == kIOReturnBadArgument && active == 0);
        if (it == 600) {
            uint8_t invalid[4] = {1};
            assert(call(Method::Destroy, invalid) == kIOReturnBadArgument);
            assert(!call(Method::Destroy, zero) && releases == 601);
            assert(call(Method::Destroy, zero) == kIOReturnNotReady);
            disconnectStream(c);
            assert(releases == 601 && !active);
            break;
        }
        req[4] = 96;
        auto result = call(Method::Create, req);
        if (failStart) {
            assert(result == kIOReturnNoResources && !active && !wideWord(out + 16));
            assert(call(Method::Destroy, zero) == kIOReturnSuccess);
            assert(call(Method::Destroy, zero) == kIOReturnNotReady);
        } else {
            assert(!result && active == 3);
            assert(word(out + 0x40) == profile.deviceType);
            uint8_t lateScratch[184] = {};
            if (it == 1) {
                alignas(4096) static uint8_t pool[193][4096];
                uint8_t alloc[48] = {}, unmap[184] = {};
                put(alloc + 8, 4096);
                put(alloc + 16, 1);
                put(alloc + 20, 7);
                put(alloc + 32, 4096);
                alloc[40] = 1;
                for (unsigned i = 0; i < 193; ++i) {
                    uintptr_t base = uintptr_t(pool[i]);
                    memcpy(alloc + 24, &base, 8);
                    assert(call(Method::Map, alloc) == (i == 192 ? kIOReturnNoSpace : kIOReturnSuccess));
                    if (!i) memcpy(unmap, out, 176);
                    if (i == 1) memcpy(lateScratch, out, 176);
                }
                unmap[176] = 1;
                assert(!call(Method::Unmap, unmap) && !call(Method::Map, alloc));
                assert(call(Method::Map, alloc) == kIOReturnBusy);
            }
            if (it % 6 == 1) {
                assert(!call(Method::Destroy, zero));
                if (it == 1) {
                    lateScratch[176] = 1;
                    assert(!call(Method::Unmap, lateScratch));
                    assert(call(Method::Unmap, lateScratch) == kIOReturnBadArgument);
                }
            } else {
                uint8_t map[48] = {7}, drop[184] = {}, cmd[2888] = {};
                map[8] = map[40] = 1;
                map[41] = 1;
                map[20] = 3;
                for (shareMode = 1; shareMode <= 3; ++shareMode) {
                    assert(call(Method::Map, map) == kIOReturnNotPermitted);
                    assert(!holderRefs && !portRefs && !clients);
                }
                shareMode = it % 2 ? (it % 4 == 1 ? 4 : 5) : 0;
                assert(!call(Method::Map, map) && !call(Method::Map, map) && clients == 1);
                assert(!holderRefs && !portRefs);
                memcpy(drop, out, 176);
                put(map, UINT32_MAX);
                map[41] = 0;
                map[20] = 5;
                map[42] = 1;
                ptr = (uintptr_t)sample;
                memcpy(map + 24, &ptr, 8);
                put(map + 32, 4096);
                assert(!call(Method::Map, map));
                memcpy(cmd + 16, out, 176);
                put(cmd + 0x160, 5);
                put(cmd + 0x128, 7);
                put(cmd + 0x154, 7);
                put(cmd + 0x12c, it);
                assert(!call(Method::Submit, cmd));
                const auto gap = activity.sequenceGap;
                assert(call(Method::Submit, cmd) == kIOReturnBadArgument);
                assert(activity.sequenceGap == gap + 1);
                const auto busy = activity.busyTarget;
                put(cmd + 0x12c, it + 1);
                assert(call(Method::Submit, cmd) == kIOReturnBusy);
                assert(activity.busyTarget == busy + 1 && !activity.busyOutput && !activity.busyReserve);
                assert(c->nextSequence == it + 1);
                put(cmd + 0x12c, it);
                assert(!call(Method::Unmap, drop) && call(Method::Unmap, drop) == kIOReturnBusy);
                if (it % 6 != 2) {
                    auto *s = &c->queue->session;
                    IOLockLock(s->lock);
                    sendErr = it % 6 == 3;
                    s->push({MediaEvtEvent, EventSourceChange});
                    s->push({MediaEvtDqbuf, TypeOutputMplane, 0});
                    s->push({MediaEvtDqbuf, TypeCaptureMplane, 1, 18432, it % 6 == 5 ? 128u : 0u, submitted.sec});
                    IOLockWakeup(s->lock, &s->events, false);
                    IOLockUnlock(s->lock);
                    auto ret = call(Method::Destroy, zero);
                    assert(((sendErr || it % 6 == 5) ? ret != 0 : ret == 0) && lastSeq == it);
                    if (!ret) {
                        assert(!clients && !active && !c->queue && surface.refs == 1);
                        assert(call(Method::Submit, cmd) == kIOReturnNotReady);
                        assert(call(Method::Map, map) == kIOReturnNotReady);
                        drop[0x98] ^= 1;
                        assert(call(Method::Unmap, drop) == kIOReturnBadArgument);
                        drop[0x98] ^= 1;
                        assert(!call(Method::Unmap, drop));
                        assert(call(Method::Unmap, drop) == kIOReturnBadArgument);
                        memcpy(drop, cmd + 16, 176);
                        assert(!call(Method::Unmap, drop));
                        assert(call(Method::Unmap, drop) == kIOReturnBadArgument);
                    }
                }
            }
        }
        disconnectStream(c);
        if (worker.joinable())
            worker.join();
        assert(!active && !clients && surface.refs == 1 && !surface.wired && releases == int(it + 1));
    }
    assert(failures == 100 && sends == 300);
    assert(imported == 200);
    assert(activity.clients == 601 && activity.creates == 500);
    assert(activity.accepted == 400 && activity.delivered == 100);
    assert(activity.maps == 400 * 3 + 193);
    // Valid but unsupported HEVC 4:0:0 monochrome alpha SPS (profile=4, 512x512).
    {
        auto *c = connectStream(21, profile);
        assert(c);
        IOExternalMethodArguments a;
        a.in[8] = 3;
        uint8_t out[3528] = {}, zero[4] = {};
        auto call = [&](Method m, uint8_t *in) {
            IOExternalMethodArguments b;
            b.selector = uint32_t(m);
            b.structureInput = in;
            b.structureInputSize = shape(m).inputBytes;
            b.structureOutput = out;
            b.structureOutputSize = shape(m).outputBytes;
            b.asyncReferenceCount = 0;
            b.asyncWakePort = 0;
            return dispatch(c, b);
        };
        assert(!dispatch(c, a));
        const uint8_t alphaParams[] = {
            0, 0, 0, 24,
            0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x04, 0x08, 0x00, 0x00, 0x03, 0x00,
            0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x5a, 0x95, 0x94, 0x09,
            0, 0, 0, 24,
            0x42, 0x01, 0x01, 0x04, 0x08, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00,
            0x03, 0x00, 0x00, 0x03, 0x00, 0x5a, 0xc0, 0x10, 0x08, 0x02, 0x01, 0x70,
            0, 0, 0, 7,
            0x44, 0x01, 0xc1, 0x72, 0xb4, 0x62, 0x40,
        };
        uint8_t req[464] = {};
        put(req, 512);
        put(req + 4, 512);
        put(req + 8, uint32_t(sizeof alphaParams) | (4u << 24));
        put(req + 12, 4);
        req[0x11c] = 6;
        req[0x15c] = uint8_t(Codec::HEVC);
        uintptr_t ptr = (uintptr_t)alphaParams;
        memcpy(req + 0x148, &ptr, 8);
        assert(call(Method::Create, req) == kIOReturnUnsupported && !active);
        assert(activity.unsupported == 1 && activity.invalid == 601 && activity.rejectedProfile == 4);
        assert(!activity.tileRejected);
        assert(call(Method::Destroy, zero) == kIOReturnSuccess && releases == 602);
        assert(call(Method::Destroy, zero) == kIOReturnNotReady);
        disconnectStream(c);
        assert(!active && !clients && releases == 602);

        // Same receiver lifecycle for a supported Main-compatible still
        // whose client asks to decode tiles onto a shared canvas.
        c = connectStream(21, profile);
        assert(c && !dispatch(c, a));
        const uint8_t stillParams[] = {
            0, 0, 0, 23,
            0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x03, 0x70, 0x00, 0x00, 0x03, 0x00,
            0xb0, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x78, 0x70, 0x24,
            0, 0, 0, 34,
            0x42, 0x01, 0x01, 0x03, 0x70, 0x00, 0x00, 0x03, 0x00, 0xb0, 0x00, 0x00,
            0x03, 0x00, 0x00, 0x03, 0x00, 0x78, 0xa0, 0x04, 0x02, 0x00, 0x80, 0x58,
            0x87, 0xb9, 0x16, 0x55, 0x37, 0x02, 0x02, 0x06, 0xa4, 0x02,
            0, 0, 0, 9,
            0x44, 0x01, 0xc0, 0x61, 0x72, 0xc8, 0x40, 0x53, 0x24,
        };
        req[0x158] = 1;
        put(req + 8, uint32_t(sizeof stillParams) | (4u << 24));
        ptr = (uintptr_t)stillParams;
        memcpy(req + 0x148, &ptr, 8);
        const auto accepted = activity.accepted;
        assert(call(Method::Create, req) == kIOReturnUnsupported);
        assert(!active && !c->queue && !c->worker && c->stage == Stage::Rejected);
        assert(activity.unsupported == 2 && activity.invalid == 601 && activity.accepted == accepted);
        assert(activity.tileRejected == 1);
        assert(call(Method::Destroy, zero) == kIOReturnSuccess && releases == 603);
        assert(call(Method::Destroy, zero) == kIOReturnNotReady);
        disconnectStream(c);
        assert(!active && !clients && releases == 603);
    }
    printf("603 connections: %d async sends, %d port releases\n", sends, releases);
    checkGridQueue(false);
    checkGridQueue(true);
    assert(!active);
    puts("PASS shared tile queue: deferred input, serial copies, EOS and premature capture failure");
}
