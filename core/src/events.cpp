#include "luzlink/events.h"

#include <algorithm>

namespace luzlink {

namespace {

Writer head(Ev kind) {
    Writer w;
    w.u8(static_cast<uint8_t>(Msg::Event));
    w.u8(static_cast<uint8_t>(kind));
    return w;
}

// A reader past the two head bytes when MESSAGE is an event of KIND.
bool open(const std::vector<uint8_t>& message, Ev kind, Reader& r) {
    if (eventKind(message) != static_cast<uint8_t>(kind)) return false;
    r = Reader(message.data() + 2, message.size() - 2);
    return true;
}

}  // namespace

std::vector<uint8_t> encodeEvent(const ProfileEvent& e) {
    Writer w = head(Ev::Profile);
    w.str(e.name.substr(0, 32));
    w.u64(e.model);
    w.u32(e.version);
    if (!e.haveMods) return w.bytes();  // no list (an older LuzLink, a test peer): shown as unknown
    const size_t n = std::min<size_t>(e.mods.size(), 200);
    w.u16(static_cast<uint16_t>(n));
    for (size_t i = 0; i < n; i++) {
        w.str(e.mods[i].name.substr(0, 64));
        w.str(e.mods[i].version.substr(0, 32));
    }
    if (e.coopFlags != 0) w.u8(e.coopFlags);
    return w.bytes();
}

std::vector<uint8_t> encodeEvent(const WorldState& e) {
    Writer w = head(Ev::World);
    Writer s;
    encode(e, s);  // the wire message, type byte included
    w.put(s.bytes().data(), s.bytes().size());
    return w.bytes();
}

std::vector<uint8_t> encodeEvent(const ProbeEvent& e, bool echo) {
    Writer w = head(echo ? Ev::ProbeEcho : Ev::Probe);
    w.u32(e.run);
    w.u32(e.index);
    w.u32(e.count);
    w.u32(static_cast<uint32_t>(e.blob.size()));
    w.put(e.blob.data(), e.blob.size());
    return w.bytes();
}

std::vector<uint8_t> encodeEvent(const NoticeEvent& e) {
    Writer w = head(Ev::Notice);
    w.str(e.text.substr(0, e.text.rfind("#log ", 0) == 0 ? 600 : 200));
    return w.bytes();
}

uint8_t eventKind(const std::vector<uint8_t>& message) {
    if (message.size() < 2 || message[0] != static_cast<uint8_t>(Msg::Event)) return 0;
    return message[1];
}

bool decodeEvent(const std::vector<uint8_t>& message, ProfileEvent& out) {
    Reader r(nullptr, 0);
    if (!open(message, Ev::Profile, r)) return false;
    out.name = r.str();
    out.model = r.u64();
    out.version = r.u32();
    if (!r.ok()) return false;
    out.mods.clear();
    out.coopFlags = 0;
    out.haveMods = !r.atEnd();
    if (!out.haveMods) return true;
    const uint16_t n = r.u16();
    for (uint16_t i = 0; i < n && r.ok(); i++) {
        ModInfo m;
        m.name = r.str();
        m.version = r.str();
        if (r.ok()) out.mods.push_back(std::move(m));
    }
    if (r.ok() && !r.atEnd()) out.coopFlags = r.u8();
    return r.ok();
}

bool decodeEvent(const std::vector<uint8_t>& message, WorldState& out) {
    Reader r(nullptr, 0);
    if (!open(message, Ev::World, r)) return false;
    if (r.u8() != static_cast<uint8_t>(Msg::World)) return false;
    return decode(r, out);
}

bool decodeEvent(const std::vector<uint8_t>& message, ProbeEvent& out) {
    Reader r(nullptr, 0);
    const uint8_t kind = eventKind(message);
    if (kind != static_cast<uint8_t>(Ev::Probe) && kind != static_cast<uint8_t>(Ev::ProbeEcho)) return false;
    r = Reader(message.data() + 2, message.size() - 2);
    out.run = r.u32();
    out.index = r.u32();
    out.count = r.u32();
    const uint32_t n = r.u32();
    if (!r.ok() || n > 256 * 1024) return false;
    const uint8_t* p = r.view(n);
    if (!p) return false;
    out.blob.assign(p, p + n);
    return r.ok() && r.atEnd();
}

bool decodeEvent(const std::vector<uint8_t>& message, NoticeEvent& out) {
    Reader r(nullptr, 0);
    if (!open(message, Ev::Notice, r)) return false;
    out.text = r.str();
    return r.ok();
}

std::vector<uint8_t> probeBlob(uint32_t run, size_t size) {
    std::vector<uint8_t> b(size);
    uint32_t x = run * 2654435761u + 1;
    for (auto& v : b) {
        x ^= x << 13, x ^= x >> 17, x ^= x << 5;
        v = static_cast<uint8_t>(x);
    }
    return b;
}

}  // namespace luzlink

namespace luzlink {

std::vector<uint8_t> encodeEvent(const MotionEvent& e) {
    Writer w = head(Ev::Motion);
    encode(e.ped, w);
    return w.bytes();
}

bool decodeEvent(const std::vector<uint8_t>& message, MotionEvent& out) {
    Reader r(nullptr, 0);
    PedState ped;
    if (!open(message, Ev::Motion, r) || r.u8() != static_cast<uint8_t>(Msg::Ped) ||
        !decode(r, ped) || r.left() || !ped.hasModel || ped.move == Move::Vehicle ||
        ped.vehicle || ped.seat != kNoSeat) return false;
    out.ped = ped;
    return true;
}

std::vector<uint8_t> encodeEvent(const PauseEvent& e) {
    Writer w = head(Ev::Pause);
    w.u8(e.paused ? 1 : 0);
    return w.bytes();
}

bool decodeEvent(const std::vector<uint8_t>& message, PauseEvent& out) {
    Reader r(nullptr, 0);
    if (!open(message, Ev::Pause, r)) return false;
    const uint8_t v = r.u8();
    out.paused = v != 0;
    return r.ok() && v <= 1;
}

}  // namespace luzlink

namespace luzlink {

std::vector<uint8_t> encodeEvent(const SpeechEvent& e) {
    Writer w = head(Ev::Speech);
    w.u32(e.context);
    w.u32(e.timeMs);
    if (e.voiceHash != 0) w.u32(e.voiceHash);
    return w.bytes();
}

bool decodeEvent(const std::vector<uint8_t>& message, SpeechEvent& out) {
    Reader r(nullptr, 0);
    if (!open(message, Ev::Speech, r)) return false;
    SpeechEvent e;
    e.context = r.u32();
    e.timeMs = r.u32();
    if (r.ok() && !r.atEnd()) e.voiceHash = r.u32();
    if (!r.ok() || !r.atEnd() || !e.context) return false;
    out = e;
    return true;
}

}  // namespace luzlink
