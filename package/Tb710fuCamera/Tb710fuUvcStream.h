// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "Tb710fuCamera.h"
#include "Tb710fuCameraState.h"
#include <string.h>

// Portable UVC state. The controller holds qLock for each queue operation.
// Only the bulk worker accesses the frame buffers and packet cursors.
namespace tb710fu_uvc {

constexpr size_t kMaxQueue = 64;
constexpr uint32_t kMaxPayload = 65536u;
constexpr uint32_t kHeaderBytes = 12u;
constexpr uint32_t kClockHz = 48000000u;
// Both the per-frame PTS and the source clock use the same wrapping clock.
// Convert to microseconds first, so long uptimes cannot overflow the product.
inline uint32_t clockTicks(uint64_t ns) {
    return uint32_t((ns / 1000u) * (kClockHz / 1000000u));
}
constexpr uint8_t kPortPowerOff = 1u;
constexpr uint8_t kPortSuspended = 2u;
constexpr uint8_t kDeviceSuspended = 4u;
constexpr uint8_t kDeconfigured = 8u;

// Read or mutate these borrowed associations only under the controller lock.
// The host clears them on destruction. A delayed power completion can only
// publish the same incarnation, even if the device address was recycled.
template<class Device>
struct Devices {
    Device *byCam[kTbCamCount]{};
    uint32_t generation[kTbCamCount]{};
    uint32_t readyMask = 0;

    uint32_t find(Device *dev) const {
        if (dev) for (uint32_t i = 0; i < kTbCamCount; ++i) if (byCam[i] == dev) return i;
        return kTbCamCount;
    }
    bool attach(uint32_t cam, Device *dev) {
        if (!dev || cam >= kTbCamCount) return false;
        if (byCam[cam] == dev) return true;
        if (byCam[cam] || find(dev) != kTbCamCount) return false;
        if (++generation[cam] == 0) ++generation[cam];
        byCam[cam] = dev;
        return true;
    }
    uint32_t detach(Device *dev) {
        const uint32_t cam = find(dev);
        if (cam < kTbCamCount) {
            byCam[cam] = nullptr;
            readyMask &= ~(1u << cam);
        }
        return cam;
    }
    bool publish(uint32_t cam, Device *dev, uint32_t token) {
        if (!dev || cam >= kTbCamCount || dev != byCam[cam] || token != generation[cam]) return false;
        readyMask |= 1u << cam;
        return true;
    }
};

inline bool allReady(uint32_t present, uint32_t ready) {
    return present && (ready & present) == present;
}

struct Sessions {
    uint32_t id[kTbCamCount]{};
    bool any() const {
        for (uint32_t i = 0; i < kTbCamCount; ++i) if (id[i]) return true;
        return false;
    }
};

struct QueuedReq {
    void *req;
    void *pipe;
    uint32_t camIdx;
    bool isBulk;
};

struct RequestQueue {
    QueuedReq entries[kMaxQueue]{};
    size_t count = 0;
    bool running = false;
    QueuedReq active{};
    int32_t cancelled = 0;
    void *pipeByCam[kTbCamCount]{};
    uint32_t generation[kTbCamCount]{};
    uint8_t paused[kTbCamCount]{};
    uint64_t idleUntil[kTbCamCount]{};

    Sessions snapshot() const {
        Sessions live{};
        for (uint32_t cam = 0; cam < kTbCamCount; ++cam)
            if (pipeByCam[cam]) live.id[cam] = generation[cam];
        return live;
    }

    void pause(uint32_t cam, uint8_t reason, bool on) {
        if (cam >= kTbCamCount) return;
        if (on) paused[cam] |= reason;
        else paused[cam] &= uint8_t(~reason);
    }

    // The two endpoints share a worker, not a liveness timer. A queued
    // bulk read is still live even when the sibling occupies the IFE for
    // longer than the timeout. Interrupt transfers cannot keep video alive.
    uint64_t expireIdle(uint64_t now) {
        uint64_t next = 0;
        for (uint32_t cam = 0; cam < kTbCamCount; ++cam) {
            const uint64_t deadline = idleUntil[cam];
            if (!deadline) continue;
            if (now < deadline) {
                if (!next || deadline < next) next = deadline;
                continue;
            }
            idleUntil[cam] = 0;
            bool queued = false;
            for (size_t i = 0; i < count; ++i) {
                if (entries[i].isBulk && entries[i].camIdx == cam &&
                    entries[i].pipe == pipeByCam[cam]) {
                    queued = true;
                    break;
                }
            }
            if (!queued) pipeByCam[cam] = nullptr;
        }
        return next;
    }

    bool push(const QueuedReq &req, bool &start, uint64_t now = 0) {
        start = false;
        if (count == kMaxQueue || req.camIdx >= kTbCamCount || !req.req || !req.pipe ||
            paused[req.camIdx]) return false;
        // The worker may be asleep or performing a blocking sensor switch.
        // Retire an expired generation before this new read becomes visible.
        if (req.isBulk && idleUntil[req.camIdx] && now >= idleUntil[req.camIdx])
            (void)expireIdle(now);
        entries[count++] = req;
        if (req.isBulk && !running) start = running = true;
        return true;
    }

    // Finish a frame on the shared IFE before switching to the other camera
    // if the current camera has another transfer ready. At EOF use FIFO.
    bool pop(QueuedReq &out, uint32_t preferred = kTbCamCount) {
        size_t next = count;
        for (size_t i = 0; i < count; ++i) {
            if (!entries[i].isBulk) continue;
            if (next == count) next = i;
            if (entries[i].camIdx == preferred) { next = i; break; }
        }
        if (next == count) return false;
        out = active = entries[next];
        idleUntil[out.camIdx] = 0;
        if (pipeByCam[out.camIdx] != out.pipe) {
            pipeByCam[out.camIdx] = out.pipe;
            if (++generation[out.camIdx] == 0) ++generation[out.camIdx];
        }
        cancelled = 0;
        for (size_t i = next + 1; i < count; ++i) entries[i - 1] = entries[i];
        --count;
        return true;
    }

    int32_t finish(uint64_t deadline = 0) {
        const int32_t status = cancelled;
        if (active.req && !status && pipeByCam[active.camIdx] == active.pipe)
            idleUntil[active.camIdx] = deadline;
        active = {};
        cancelled = 0;
        return status;
    }

    // A pipe abort owns queued requests. In-flight requests remain owned
    // by the worker until the buffer is no longer in use.
    size_t abort(void *pipe, uint32_t cam, int32_t status, void **out, bool bulkOnly = false) {
        if (active.req && (!pipe || pipe == active.pipe) &&
            (cam == kTbCamCount || cam == active.camIdx)) cancelled = status;
        for (uint32_t i = 0; i < kTbCamCount; ++i) {
            if ((!pipe || pipe == pipeByCam[i]) && (cam == kTbCamCount || cam == i)) {
                pipeByCam[i] = nullptr;
                idleUntil[i] = 0;
            }
        }
        size_t keep = 0, removed = 0;
        for (size_t i = 0; i < count; ++i) {
            const QueuedReq &entry = entries[i];
            if ((!pipe || pipe == entry.pipe) && (cam == kTbCamCount || cam == entry.camIdx) &&
                (!bulkOnly || entry.isBulk)) {
                out[removed++] = entry.req;
            } else {
                entries[keep++] = entry;
            }
        }
        count = keep;
        return removed;
    }

    size_t failStart(void **out) {
        running = false;
        return abort(nullptr, kTbCamCount, 0, out, true);
    }

    // Call after closing the sensor. A request queued during close must
    // either see running=false and start a worker, or be taken by this one.
    bool retireIfIdle() {
        for (size_t i = 0; i < count; ++i) if (entries[i].isBulk) return false;
        running = false;
        for (auto &pipe : pipeByCam) pipe = nullptr;
        for (auto &deadline : idleUntil) deadline = 0;
        return true;
    }
};

struct Frame {
    uint32_t offset = kTbCamOutYuy2Bytes;
    uint32_t pts = 0;
    uint8_t fid[kTbCamCount]{};

    bool complete() const { return offset == kTbCamOutYuy2Bytes; }
    void discard() { offset = kTbCamOutYuy2Bytes; }

    void begin(uint32_t cam, uint32_t timestamp) {
        offset = 0;
        pts = timestamp;
        fid[cam] ^= 1u;
    }

    // Advance only after both writes succeed. The host discards a failed
    // transfer, so drop the remaining frame and resync on the next FID.
    template<class Buffer>
    uint32_t write(Buffer *buf, uint32_t length, uint32_t cam,
                   const uint8_t *pixels, uint64_t transferNs) {
        if (!buf || !pixels || cam >= kTbCamCount || length <= kHeaderBytes || complete()) {
            discard();
            return 0;
        }
        const uint32_t cap = (length < kMaxPayload ? length : kMaxPayload) - kHeaderBytes;
        const uint32_t rem = kTbCamOutYuy2Bytes - offset;
        const uint32_t payload = rem < cap ? rem : cap;
        uint8_t hdr[kHeaderBytes]{};
        hdr[0] = uint8_t(kHeaderBytes);
        hdr[1] = uint8_t(fid[cam] | 0x8cu | (payload == rem ? 0x02u : 0x00u));
        memcpy(hdr + 2, &pts, 4);
        // Each payload carries a correlated SCR pair. A sibling pipe can
        // hold the IFE for many USB frames between two reads of this frame.
        const uint32_t stc = clockTicks(transferNs);
        const uint16_t sof = uint16_t((transferNs / 1000000u) & 0x7ffu);
        memcpy(hdr + 6, &stc, 4);
        memcpy(hdr + 10, &sof, 2);
        if (buf->writeBytes(0, hdr, kHeaderBytes) != kHeaderBytes ||
            buf->writeBytes(kHeaderBytes, pixels + offset, payload) != payload) {
            discard();
            return 0;
        }
        offset += payload;
        return kHeaderBytes + payload;
    }
};

enum class Result { Ready, NoMemory, Open, Grab, Close, Timeout, Aborted };

// An already converted YUY2 frame belongs to its USB pipe, not to the IFE.
// Interleaved requests may drain both frames without reopening either sensor
// until a fresh frame is needed. Allocate the second buffer only on demand.
struct Streams {
    struct Lane {
        Frame frame{};
        uint8_t *pixels = nullptr;
        uint32_t session = 0;
        tb710fu_camera::StreamSettings settings{};
        bool resume = false;
    } lanes[kTbCamCount]{};
    uint32_t openCam = kTbCamCount;
    uint32_t lastSeq = 0;

    bool stale(const Sessions &live) const {
        for (uint32_t c = 0; c < kTbCamCount; ++c)
            if (lanes[c].session && lanes[c].session != live.id[c]) return true;
        return false;
    }

    template<class Backend>
    Result close(Backend &hw, bool switching = false) {
        if (openCam == kTbCamCount) return Result::Ready;
        const uint32_t cam = openCam;
        openCam = kTbCamCount;
        lastSeq = 0;
        Lane &lane = lanes[cam];
        const Result rc = hw.close(cam, switching ? &lane.settings : nullptr);
        lane.resume = switching && rc == Result::Ready;
        return rc;
    }

    template<class Backend>
    Result retire(Backend &hw, const Sessions &live) {
        Result rc = Result::Ready;
        for (uint32_t c = 0; c < kTbCamCount; ++c) {
            Lane &lane = lanes[c];
            if (!lane.session || lane.session == live.id[c]) continue;
            if (openCam == c) rc = close(hw);
            lane.frame.discard();
            if (lane.pixels) hw.freeFrame(lane.pixels);
            lane.pixels = nullptr;
            lane.session = 0;
            lane.resume = false;
        }
        return rc;
    }

    template<class Backend>
    Result prepare(Backend &hw, uint32_t cam, uint32_t session) {
        if (cam >= kTbCamCount || !session) return Result::Aborted;
        Lane &lane = lanes[cam];
        if (lane.session && lane.session != session) return Result::Aborted;
        if (!lane.pixels) {
            lane.pixels = hw.allocFrame();
            if (!lane.pixels) return Result::NoMemory;
            lane.session = session;
        }
        if (!lane.frame.complete()) return Result::Ready;
        if (openCam != cam) {
            // Only a successful handoff between live USB sessions can retain
            // image settings. Abort, timeout and idle reopen start cold.
            const Result rc = close(hw, true);
            if (rc != Result::Ready) { lane.resume = false; return rc; }
            const Result opened = hw.open(cam, lane.resume ? &lane.settings : nullptr);
            lane.resume = false;
            if (opened != Result::Ready) return opened;
            openCam = cam;
            lastSeq = 0;
        }
        const Result rc = hw.grab(cam, lane.pixels, &lastSeq);
        if (rc != Result::Ready) {
            (void)close(hw);
            return rc;
        }
        lane.frame.begin(cam, hw.timestamp());
        return Result::Ready;
    }
};

} // namespace tb710fu_uvc
