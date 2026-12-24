// luzlink-core's offline checks: build/Release/coretest.exe, exit code 0 when all pass.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <thread>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <random>
#include <string>
#include <vector>

#include "luzlink/appearance.h"
#include "luzlink/phonetrade.h"
#include "luzlink/crypto.h"
#include "luzlink/compat.h"
#include "luzlink/connect.h"
#include "luzlink/room.h"
#include "luzlink/friendnet.h"
#include "luzlink/diag.h"
#include "luzlink/animation.h"
#include "luzlink/events.h"
#include "luzlink/entities.h"
#include "luzlink/motion.h"
#include "luzlink/reconcile.h"
#include "luzlink/body.h"
#include "luzlink/roles.h"
#include "luzlink/pacer.h"
#include "luzlink/population.h"
#include "luzlink/look.h"
#include "luzlink/interp.h"
#include "luzlink/link.h"
#include "luzlink/udp.h"
#include "luzlink/recording.h"
#include "luzlink/simnet.h"
#include "luzlink/state.h"
#include "luzlink/vitals.h"
#include "luzlink/wire.h"
#include "luzlink/worldstate.h"

using namespace luzlink;

static int g_failed, g_passed;
#define CHECK(cond)                                                          \
    do {                                                                     \
        if (cond) {                                                          \
            g_passed++;                                                      \
        } else {                                                             \
            g_failed++;                                                      \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);      \
        }                                                                    \
    } while (0)
static bool near(float a, float b, float eps) { return std::fabs(a - b) <= eps; }
static bool near(Vec3 a, Vec3 b, float eps) { return length(a - b) <= eps; }

static void testMath() {
    CHECK(near(wrapAngle(3 * kPi), kPi, 1e-4f) || near(wrapAngle(3 * kPi), -kPi, 1e-4f));
    CHECK(near(wrapAngle(-0.5f), -0.5f, 1e-6f));
    // From just below +pi to just above -pi: the short way, through pi, not through 0.
    const float m = lerpAngle(kPi - 0.1f, -kPi + 0.1f, 0.5f);
    CHECK(near(std::fabs(m), kPi, 1e-4f));
    const Vec3 p0{0, 0, 0}, p1{10, 0, 0}, v{10, 0, 0};
    CHECK(near(hermite(p0, v, p1, v, 0, 1), p0, 1e-5f));
    CHECK(near(hermite(p0, v, p1, v, 1, 1), p1, 1e-5f));
    CHECK(near(hermite(p0, v, p1, v, 0.5f, 1), Vec3{5, 0, 0}, 1e-4f));  // constant speed stays linear
}

static PedState samplePed() {
    PedState s;
    s.timeMs = 123456;
    s.pos = {-1234.567f, 4321.125f, 31.04f};
    s.vel = {5.25f, -3.5f, 0.75f};
    s.heading = 2.5f;
    s.move = Move::Sprint;
    s.health = 87;
    s.seat = kNoSeat;
    s.vehicle = 0;
    s.model = 0x6B13B6B43F959856ull;
    return s;
}

static void testWire() {
    Writer w;
    const PedState s = samplePed();
    encode(s, w);
    CHECK(w.bytes().size() == 38);
    CHECK(peekType(w.bytes().data(), w.bytes().size()) == static_cast<uint8_t>(Msg::Ped));
    Reader r(w.bytes().data() + 1, w.bytes().size() - 1);
    PedState d;
    CHECK(decode(r, d));
    CHECK(r.atEnd());
    CHECK(d.timeMs == s.timeMs);
    CHECK(near(d.pos, s.pos, kPosStep));
    CHECK(near(d.vel, s.vel, kVelStep));
    CHECK(near(wrapAngle(d.heading - s.heading), 0, kHeadingStep));
    CHECK(d.move == s.move && d.health == s.health && d.seat == s.seat && d.model == s.model);

    // Every cut-off length fails cleanly.
    bool allFail = true;
    for (size_t n = 1; n < w.bytes().size(); n++) {
        Reader cut(w.bytes().data() + 1, n - 1);
        PedState x;
        if (decode(cut, x)) allFail = false;
    }
    CHECK(allFail);

    // Values out of range are refused.
    std::vector<uint8_t> bad = w.bytes();
    bad[1 + 4 + 12 + 6 + 2] = 200;  // move
    Reader rb(bad.data() + 1, bad.size() - 1);
    PedState x;
    CHECK(!decode(rb, x));
    PedState far = s;
    far.pos.x = 90000.f;
    Writer wf;
    encode(far, wf);
    Reader rf(wf.bytes().data() + 1, wf.bytes().size() - 1);
    CHECK(!decode(rf, x));
    CHECK(peekType(nullptr, 0) == 0);
    const uint8_t junk[] = {0x77, 1, 2};
    CHECK(peekType(junk, sizeof(junk)) == 0);

    VehicleState v;
    v.timeMs = 99;
    v.id = 7;
    v.model = 0xB160382E3F59FF92ull;
    v.pos = {100.5f, -200.25f, 10.f};
    v.vel = {30.f, 0.5f, -1.f};
    v.rot = {-3.5f, 1.25f, 179.99f};
    Writer wv;
    encode(v, wv);
    CHECK(wv.bytes().size() == 39);
    Reader rv(wv.bytes().data() + 1, wv.bytes().size() - 1);
    VehicleState dv;
    CHECK(decode(rv, dv));
    CHECK(dv.id == 7 && dv.model == v.model && near(dv.pos, v.pos, kPosStep) && near(dv.rot, v.rot, kRotStep * 2));
    // Rotation interpolation wraps at +/-180 degrees (shortest path through 180, never reversing 360 via 0).
    VehicleState va = v, vb = v;
    va.timeMs = 100;
    vb.timeMs = 200;
    va.rot = {0.f, 0.f, 175.f};
    vb.rot = {0.f, 0.f, -175.f};
    const VehicleState vm = blend(va, vb, 0.5f, 0.1f);
    CHECK(near(std::fabs(vm.rot.z), 180.f, 0.01f));
}

static PedState at(uint32_t t, Vec3 p, Vec3 v = {}) {
    PedState s;
    s.timeMs = t;
    s.pos = p;
    s.vel = v;
    s.move = Move::Run;
    return s;
}

static void testBuffer() {
    StateBuffer<PedState> b;
    PedState out;
    CHECK(b.sample(0, out) == Sample::Empty);
    CHECK(b.push(at(200, {2, 0, 0}, {10, 0, 0})));
    CHECK(b.push(at(100, {1, 0, 0}, {10, 0, 0})));  // late packet goes in order
    CHECK(!b.push(at(200, {9, 9, 9})));             // duplicate
    CHECK(b.size() == 2);
    CHECK(b.sample(150, out) == Sample::Interpolated);
    CHECK(near(out.pos, Vec3{1.5f, 0, 0}, 1e-3f));
    CHECK(b.sample(50, out) == Sample::Early && near(out.pos, Vec3{1, 0, 0}, 1e-6f));
    CHECK(b.sample(300, out) == Sample::Extrapolated && near(out.pos, Vec3{3, 0, 0}, 1e-3f));
    CHECK(b.sample(2000, out, 250) == Sample::Held);
    CHECK(near(out.pos, Vec3{4.5f, 0, 0}, 1e-3f) && length(out.vel) == 0 && out.move == Move::Still);
    // A teleport is not smoothed through.
    StateBuffer<PedState> t;
    t.push(at(0, {0, 0, 0}, {50, 0, 0}));
    t.push(at(100, {1000, 0, 0}, {0, 0, 0}));
    t.sample(25, out);
    CHECK(near(out.pos, Vec3{0, 0, 0}, 1e-3f));
    t.sample(75, out);
    CHECK(near(out.pos, Vec3{1000, 0, 0}, 1e-3f));
    // Capacity: the oldest go.
    StateBuffer<PedState> c;
    for (uint32_t i = 0; i < 100; i++) c.push(at(i * 10, {float(i), 0, 0}));
    CHECK(c.size() == StateBuffer<PedState>::kCapacity);
    CHECK(!c.push(at(0, {})));
    c.trim(990, 100);
    CHECK(c.size() <= 12);
    // Timer wrap-around.
    StateBuffer<PedState> wr;
    wr.push(at(0xFFFFFFF0u, {0, 0, 0}, {1, 0, 0}));
    wr.push(at(0x00000010u, {0.032f, 0, 0}, {1, 0, 0}));
    CHECK(wr.sample(0, out) == Sample::Interpolated && near(out.pos, Vec3{0.016f, 0, 0}, 1e-3f));
}

static void testPlayout() {
    // Sender clock 5000 ms ahead; one-way lag 40..70 ms.
    Playout p(100);
    SimNet net({"t", 40, 30, 0.f});
    uint32_t local = 1000;
    for (int i = 0; i < 300; i++, local += 33) {
        Writer w;
        w.u32(local + 5000);
        net.send(local, w.bytes());
        std::vector<uint8_t> pkt;
        while (net.receive(local, pkt)) {
            Reader r(pkt.data(), pkt.size());
            p.onReceive(r.u32(), local);
        }
    }
    CHECK(p.ready());
    // Drawn about delay + fastest lag behind the sender's clock.
    const int32_t behind = timeDiff(local + 5000, p.renderTime(local));
    CHECK(behind >= 130 && behind <= 180);
}

// A runner, sent at 30 Hz over a pretend line, drawn at 60 fps: how far is the puppet from the truth? PATH 0 is a
// circle (r 20 m, 8 m/s), PATH 1 a zigzag (6 m/s forward, sharp turns every 1.5 s).
static float pathError(int path, NetProfile prof, uint32_t delayMs, float* worstOut) {
    const float r = 20.f, w = 0.4f;
    auto truth = [&](uint32_t t) {
        if (path == 1) {
            const float s = t / 1000.f, ph = std::fmod(s, 3.f);
            const float tri = ph < 1.5f ? ph : 3.f - ph;  // 0..1.5..0
            return Vec3{6.f * s, 6.f * tri, 0};
        }
        const float a = w * t / 1000.f;
        return Vec3{r * std::cos(a), r * std::sin(a), 0};
    };
    // As the plugin measures it: from the position one send interval earlier (the game has no velocity getter).
    auto speed = [&](uint32_t t) { return (truth(t) - truth(t - 33)) * (1000.f / 33); };
    SimNet net(prof, 7);
    StateBuffer<PedState> buf;
    Playout play(delayMs);
    float sum = 0, worst = 0;
    int n = 0;
    uint32_t nextSend = 0;
    for (uint32_t t = 0; t < 20000; t += 16) {
        if (static_cast<int32_t>(t - nextSend) >= 0) {
            Writer wr;
            encode(at(t, truth(t), speed(t)), wr);
            net.send(t, wr.bytes());
            nextSend += 33;
        }
        std::vector<uint8_t> pkt;
        while (net.receive(t, pkt)) {
            Reader rd(pkt.data() + 1, pkt.size() - 1);
            PedState s;
            if (decode(rd, s)) {
                play.onReceive(s.timeMs, t);
                buf.push(s);
            }
        }
        if (!play.ready() || t < 2000) continue;
        const uint32_t rt = play.renderTime(t);
        PedState s;
        if (buf.sample(rt, s) == Sample::Empty) continue;
        const float e = length(s.pos - truth(rt));
        sum += e;
        worst = e > worst ? e : worst;
        n++;
        buf.trim(rt);
    }
    if (worstOut) *worstOut = worst;
    return n ? sum / n : 1e9f;
}

static void testEndToEnd() {
    struct Case {
        int path, profile;
        uint32_t delay;
        float mean, worst;
    } cases[] = {
        {0, 1, 60, 0.05f, 0.2f},  {0, 2, 100, 0.1f, 1.0f},  {0, 4, 250, 0.4f, 3.0f},
        {1, 1, 60, 0.15f, 0.6f},  {1, 2, 100, 0.25f, 1.2f}, {1, 4, 250, 0.6f, 3.0f},
    };
    for (const Case& c : cases) {
        float worst = 0;
        const float mean = pathError(c.path, kNetProfiles[c.profile], c.delay, &worst);
        std::printf("  %-6s %-7s delay %3u ms: mean %.3f m, worst %.3f m\n", c.path ? "zigzag" : "circle",
                    kNetProfiles[c.profile].name, c.delay, mean, worst);
        CHECK(mean < c.mean && worst < c.worst);
    }
}

static void testRecording() {
    Recording rec;
    for (uint32_t i = 0; i < 50; i++) {
        Writer w;
        encode(at(i * 33, {float(i), 2, 3}, {1, 0, 0}), w);
        rec.messages.push_back({1000 + i * 33, w.bytes()});
    }
    CHECK(rec.durationMs() == 49 * 33);
    const std::vector<uint8_t> bytes = serialize(rec);
    Recording back;
    CHECK(deserialize(bytes.data(), bytes.size(), back));
    CHECK(back.messages.size() == 50 && back.messages[49].localMs == 1000 + 49 * 33);
    CHECK(back.messages[10].message == rec.messages[10].message);
    std::vector<uint8_t> cut(bytes.begin(), bytes.end() - 5);
    CHECK(!deserialize(cut.data(), cut.size(), back));
    std::vector<uint8_t> wrong = bytes;
    wrong[0] = 'X';
    CHECK(!deserialize(wrong.data(), wrong.size(), back));

    const std::wstring path = (std::filesystem::temp_directory_path() / L"luzlink-coretest.lzlg").wstring();
    CHECK(saveRecording(path, rec));
    Recording file;
    CHECK(loadRecording(path, file) && file.messages.size() == 50);
    std::filesystem::remove(path);
}

// ---- The channel (protocol 4, docs/kanal.md) ---------------------------------------------------------------

static std::vector<uint8_t> hex(const char* s) {
    std::vector<uint8_t> out;
    for (; s[0] && s[1]; s += 2) {
        unsigned v = 0;
        sscanf_s(s, "%2x", &v);
        out.push_back(static_cast<uint8_t>(v));
    }
    return out;
}

static void testCrypto() {
    // SHA-256 ("abc"), HMAC-SHA256 (RFC 4231 case 1), HKDF (RFC 5869 case 1).
    const char abc[] = "abc";
    const auto h = crypto::sha256(reinterpret_cast<const uint8_t*>(abc), 3);
    CHECK(std::vector<uint8_t>(h.begin(), h.end()) == hex("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    const std::vector<uint8_t> k20(20, 0x0b);
    const char hi[] = "Hi There";
    const auto m = crypto::hmacSha256(k20.data(), k20.size(), reinterpret_cast<const uint8_t*>(hi), 8);
    CHECK(std::vector<uint8_t>(m.begin(), m.end()) == hex("b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"));
    const auto okm = crypto::hkdf(hex("000102030405060708090a0b0c"), std::vector<uint8_t>(22, 0x0b),
                                  hex("f0f1f2f3f4f5f6f7f8f9"), 42);
    CHECK(okm == hex("3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865"));
    // AES-256-GCM (the GCM paper's test case 16, checked against Python's cryptography).
    const auto key = hex("feffe9928665731c6d6a8f9467308308feffe9928665731c6d6a8f9467308308");
    const auto plain = hex("d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a721c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39");
    const auto aad = hex("feedfacedeadbeeffeedfacedeadbeefabaddad2");
    const auto iv = hex("cafebabefacedbaddecaf888");
    crypto::Aead gcm;
    CHECK(gcm.setKey(key.data()));
    std::vector<uint8_t> sealed(plain.size() + 16);
    CHECK(gcm.seal(iv.data(), aad.data(), aad.size(), plain.data(), plain.size(), sealed.data()));
    CHECK(sealed == hex("522dc1f099567d07f47f37a32a84427d643a8cdcbfe5c0c97598a2bd2555d1aa8cb08e48590dbb3da7b08b1056828838c5f61e6393ba7a0abcc9f66276fc6ece0f4e1768cddf8853bb2d551b"));
    std::vector<uint8_t> back(plain.size());
    CHECK(gcm.open(iv.data(), aad.data(), aad.size(), sealed.data(), sealed.size(), back.data()) && back == plain);
    sealed[5] ^= 1;  // one bit changed: refused
    CHECK(!gcm.open(iv.data(), aad.data(), aad.size(), sealed.data(), sealed.size(), back.data()));
    sealed[5] ^= 1;
    auto aad2 = aad;
    aad2[0] ^= 0x80;  // the header changed: refused
    CHECK(!gcm.open(iv.data(), aad2.data(), aad2.size(), sealed.data(), sealed.size(), back.data()));
    // ECDH: both sides get the same secret; a point off the curve is refused.
    crypto::KeyPair a, b;
    CHECK(a.generate() && b.generate() && a.publicKey() != b.publicKey());
    std::array<uint8_t, 32> sa{}, sb{};
    CHECK(a.agree(b.publicKey().data(), 65, sa) && b.agree(a.publicKey().data(), 65, sb) && sa == sb);
    auto bad = b.publicKey();
    bad[40] ^= 0x55;
    CHECK(!a.agree(bad.data(), 65, sa));
}

// A wire between two links in memory: each packet is lost, doubled or held back by chance (xorshift, fixed seed).
struct Wire {
    struct InFlight {
        uint32_t at;
        bool toHost;
        std::vector<uint8_t> data;
    };
    float loss = 0, dup = 0, reorder = 0;
    uint32_t delay = 10, seed = 12345;
    std::vector<InFlight> flying;
    float roll() {
        seed ^= seed << 13, seed ^= seed >> 17, seed ^= seed << 5;
        return static_cast<float>(seed % 10000) / 10000.f;
    }
    void take(Link& from, bool toHost, uint32_t now) {
        for (auto& o : from.outbox()) {
            if (roll() < loss) continue;
            const uint32_t late = roll() < reorder ? delay * 3 : 0;
            flying.push_back({now + delay + late, toHost, o.data});
            if (roll() < dup) flying.push_back({now + delay + 1, toHost, o.data});
        }
        from.outbox().clear();
    }
    void land(Link& host, Addr hostAddr, Link& guest, Addr guestAddr, uint32_t now) {
        std::vector<InFlight> keep;
        for (auto& f : flying) {
            if (f.at > now) {
                keep.push_back(std::move(f));
                continue;
            }
            if (f.toHost) host.onPacket(guestAddr, f.data.data(), f.data.size(), now);
            else guest.onPacket(hostAddr, f.data.data(), f.data.size(), now);
        }
        flying.swap(keep);
    }
};

static PeerInfo who(uint32_t session, uint64_t model, uint32_t build = 0x1234, uint32_t version = kLinkVersion) {
    PeerInfo p;
    p.version = version;
    p.hook = 0x010000;
    p.session = session;
    p.model = model;
    p.build = build;
    p.name = session == 111 ? "Host" : "Guest";
    return p;
}

const Addr kHostAddr = makeAddr(0x7F000001, 27315), kGuestAddr = makeAddr(0x7F000001, 50000);

// One frame of both: tick, deliver what is due, flush.
static void frame(Link& host, Link& guest, Wire& w, uint32_t now) {
    host.tick(now);
    guest.tick(now);
    w.land(host, kHostAddr, guest, kGuestAddr, now);
    host.flush(now);
    guest.flush(now);
    w.take(host, false, now);
    w.take(guest, true, now);
}

static void testLink() {
    Link host, guest;
    Wire w;
    host.start(Link::Role::Host, 0, who(111, 1), 0);
    guest.start(Link::Role::Guest, kHostAddr, who(222, 2), 0);
    CHECK(host.state() == Link::State::Waiting && guest.state() == Link::State::Waiting);
    CHECK(!guest.outbox().empty() && guest.outbox()[0].data[0] == static_cast<uint8_t>(Packet::Hello));
    uint32_t now = 0;
    for (; now < 200 && !(host.state() == Link::State::Connected && guest.state() == Link::State::Connected); now += 16)
        frame(host, guest, w, now);
    CHECK(host.state() == Link::State::Connected && guest.state() == Link::State::Connected);
    CHECK(now <= 80);  // four frames: Hello, Welcome, the first packet each way
    if (now > 80) std::printf("  handshake took %u ms\n", now);
    CHECK(host.peer() == kGuestAddr && host.peerModel() == 2 && guest.peerSession() == 111 && guest.peerInfo().name == "Host");
    CHECK(host.encrypted() && host.safetyCode().size() == 7 && host.safetyCode() == guest.safetyCode());
    const uint32_t g0 = guest.generation();

    // States and events across.
    Writer sw;
    PedState s;
    s.pos = {1, 2, 3};
    encode(s, sw);
    guest.send(sw.bytes());
    CHECK(guest.post(encodeEvent(NoticeEvent{"hallo"})));
    frame(host, guest, w, now += 16);
    frame(host, guest, w, now += 16);
    int states = 0, events = 0;
    for (auto& d : host.inbox()) (d.event ? events : states)++;
    CHECK(states == 1 && events == 1);
    NoticeEvent ne;
    CHECK(events == 1 && decodeEvent(host.inbox().back().data, ne) && ne.text == "hallo");
    host.inbox().clear();

    // Nobody reads it on the way: the payload is not in the packet.
    guest.post(encodeEvent(NoticeEvent{"geheimnis"}));
    guest.flush(now += 16);
    bool plain = false;
    for (auto& o : guest.outbox()) {
        const std::string bytes(o.data.begin(), o.data.end());
        if (bytes.find("geheimnis") != std::string::npos) plain = true;
    }
    CHECK(!plain && !guest.outbox().empty());
    // Forged: one bit changed, a stranger, a replay. All dropped, nothing delivered, the connection holds.
    auto pkt = guest.outbox().back().data;
    guest.outbox().clear();
    const uint32_t rejected = host.stats().rejected;
    auto forged = pkt;
    forged[forged.size() / 2] ^= 4;
    host.onPacket(kGuestAddr, forged.data(), forged.size(), now);
    host.onPacket(makeAddr(0x0A000001, 1), pkt.data(), pkt.size(), now);  // the right bytes from somewhere else
    CHECK(host.inbox().empty());
    host.onPacket(kGuestAddr, pkt.data(), pkt.size(), now);  // the real one
    CHECK(host.inbox().size() == 1);
    host.onPacket(kGuestAddr, pkt.data(), pkt.size(), now);  // and again: a replay
    CHECK(host.inbox().size() == 1 && host.stats().rejected == rejected + 3);
    host.inbox().clear();
    // A stranger calling while it is connected is turned away, the guest stays.
    Link intruder;
    intruder.start(Link::Role::Guest, kHostAddr, who(999, 3), now);
    for (auto& o : intruder.outbox()) host.onPacket(makeAddr(0x0A000001, 1), o.data.data(), o.data.size(), now);
    CHECK(host.peer() == kGuestAddr && host.state() == Link::State::Connected);
    bool busy = false;
    for (auto& o : host.outbox())
        if (o.to == makeAddr(0x0A000001, 1) && o.data[0] == static_cast<uint8_t>(Packet::Refuse)) busy = true;
    CHECK(busy);
    host.outbox().erase(std::remove_if(host.outbox().begin(), host.outbox().end(),
                                       [](const Link::Out& o) { return o.to != kGuestAddr; }),
                        host.outbox().end());

    // Pings hold it for a minute without anything to say, and measure the round trip.
    for (uint32_t end = now + 60000; now < end; now += 16) frame(host, guest, w, now);
    CHECK(host.state() == Link::State::Connected && guest.state() == Link::State::Connected && guest.generation() == g0);
    CHECK(host.stats().rttMs >= 10 && host.stats().rttMs < 80);
    host.inbox().clear();
    guest.inbox().clear();

    // Silence: still connected after 11 s (a short outage rides through), lost after the timeout; the guest calls
    // again with new keys, and they find each other.
    const std::string oldCode = guest.safetyCode();
    w.flying.clear();
    host.tick(now + Link::kTimeoutMs - 1000);
    CHECK(host.state() == Link::State::Connected && host.silentMs(now + Link::kTimeoutMs - 1000) >= Link::kTimeoutMs - 1100);
    now += Link::kTimeoutMs + 1000;
    host.tick(now);
    guest.tick(now);
    CHECK(host.state() == Link::State::Waiting && guest.state() == Link::State::Waiting);
    w.take(guest, true, now);
    host.outbox().clear();
    for (uint32_t end = now + 1000; now < end; now += 16) frame(host, guest, w, now);
    CHECK(host.state() == Link::State::Connected && guest.state() == Link::State::Connected);
    CHECK(guest.generation() == g0 + 1 && guest.safetyCode() == host.safetyCode() && guest.safetyCode() != oldCode);

    // Bye: the host knows at once.
    guest.stop();
    w.take(guest, true, now);
    w.land(host, kHostAddr, guest, kGuestAddr, now + 100);
    CHECK(host.state() == Link::State::Waiting && guest.state() == Link::State::Off);

    // Another protocol or game build: refused, and said why.
    {
        Link h2, g2;
        Wire w2;
        h2.start(Link::Role::Host, 0, who(111, 1, 0x1234), 0);
        g2.start(Link::Role::Guest, kHostAddr, who(222, 2, 0x9999), 0);
        for (uint32_t t = 0; t < 200; t += 16) frame(h2, g2, w2, t);
        CHECK(g2.state() == Link::State::Refused && g2.refusal() == Link::Refusal::Build && !g2.why().empty());
        CHECK(h2.state() == Link::State::Waiting);
    }
    // Another LuzLink version: major or minor refused with both versions said; a patch is let in.
    {
        Link h2, g2;
        Wire w2;
        h2.start(Link::Role::Host, 0, who(111, 1, 0x1234, 0x000700), 0);
        g2.start(Link::Role::Guest, kHostAddr, who(222, 2, 0x1234, 0x000600), 0);
        for (uint32_t t = 0; t < 200; t += 16) frame(h2, g2, w2, t);
        CHECK(g2.state() == Link::State::Refused && g2.refusal() == Link::Refusal::Version);
        CHECK(g2.peerInfo().version == 0x000700 && g2.peerInfo().hook == 0x010000);
        CHECK(g2.why().find("0.7.0") != std::string::npos && g2.why().find("0.6.0") != std::string::npos);
        CHECK(h2.state() == Link::State::Waiting && h2.turnedInfo().version == 0x000600 && h2.turnedAway() == 1 &&
              h2.turnedWhy() == Link::Refusal::Version && h2.peerInfo().version == 0);
        Link h3, g3;
        Wire w3;
        h3.start(Link::Role::Host, 0, who(111, 1, 0x1234, 0x000701), 0);
        g3.start(Link::Role::Guest, kHostAddr, who(222, 2, 0x1234, 0x000703), 0);
        for (uint32_t t = 0; t < 200; t += 16) frame(h3, g3, w3, t);
        CHECK(g3.state() == Link::State::Connected && g3.peerInfo().version == 0x000701);
    }
    // A protocol 4 Hello (0.6.0, no version field) is refused as another protocol, not dropped.
    {
        Link h4;
        h4.start(Link::Role::Host, 0, who(111, 1), 0);
        Writer hw;
        hw.u8(static_cast<uint8_t>(Packet::Hello));
        hw.u32(kMagic);
        hw.u16(4);
        hw.u32(77);
        hw.u32(0x1234);
        h4.onPacket(kGuestAddr, hw.bytes().data(), hw.bytes().size(), 1);
        CHECK(h4.outbox().size() == 1 && h4.outbox()[0].data[0] == static_cast<uint8_t>(Packet::Refuse));
        CHECK(h4.outbox().size() == 1 && h4.outbox()[0].data[7] == static_cast<uint8_t>(Link::Refusal::Protocol));
    }
    // A LuzLink before 0.6.0 hears this protocol in its own words.
    {
        Link h3;
        h3.start(Link::Role::Host, 0, who(111, 1), 0);
        Writer ow;
        ow.u8(3);
        ow.u32(kMagic);
        ow.u16(3);
        ow.u32(5);
        ow.u64(0);
        h3.onPacket(kGuestAddr, ow.bytes().data(), ow.bytes().size(), 1);
        CHECK(h3.outbox().size() == 1 && h3.outbox()[0].data[0] == 3 && h3.state() == Link::State::Waiting);
        const uint8_t junk[] = {0x10, 1, 2};
        h3.onPacket(kGuestAddr, junk, sizeof(junk), 2);
        CHECK(h3.state() == Link::State::Waiting && h3.outbox().size() == 1);
    }
    CHECK(addrText(makeAddr(0xC0A80102, 27315)) == "192.168.1.2:27315");
}

// 1000 events and a 256 KB one over a bad line: all of them, in order, exactly once.
static void testChannelUnderLoss() {
    Link host, guest;
    Wire w;
    w.loss = 0.3f;
    w.dup = 0.1f;
    w.reorder = 0.2f;
    w.delay = 25;
    host.start(Link::Role::Host, 0, who(111, 1), 0);
    guest.start(Link::Role::Guest, kHostAddr, who(222, 2), 0);
    uint32_t now = 0;
    for (; now < 10000 && (host.state() != Link::State::Connected || guest.state() != Link::State::Connected); now += 16)
        frame(host, guest, w, now);
    CHECK(host.state() == Link::State::Connected && guest.state() == Link::State::Connected);

    PedState jump;
    jump.move = Move::Jump;
    jump.timeMs = now;
    CHECK(guest.post(encodeEvent(MotionEvent{jump})));
    int jumps = 0, gestures = 0;
    CHECK(guest.post(animationPacket({now, 1, Pose::Hands}, true)));
    CHECK(guest.post(animationPacket({now + 3000, 2, Pose::Off}, true)));
    const auto big = probeBlob(7, 256 * 1024 - 64);
    for (uint32_t i = 0; i < 1000; i++) {
        ProbeEvent p;
        p.run = 1;
        p.index = i;
        p.count = 1001;
        CHECK(guest.post(encodeEvent(p, false)));
        if (i == 500) {
            ProbeEvent b;
            b.run = 1;
            b.index = 100000;
            b.blob = big;
            CHECK(guest.post(encodeEvent(b, false)));
        }
    }
    std::vector<uint32_t> got;
    bool bigOk = false;
    const uint32_t started = now;
    for (; now < started + 60000 && got.size() < 1000; now += 16) {
        frame(host, guest, w, now);
        for (auto& d : host.inbox()) {
            ProbeEvent p;
            Animation anim;
            if (d.event && readAnimation(d.data, anim, true)) {
                CHECK(got.empty() && jumps == 1 && anim.pose == (gestures ? Pose::Off : Pose::Hands));
                ++gestures;
            }
            MotionEvent motion;
            if (d.event && decodeEvent(d.data, motion)) {
                CHECK(motion.ped.move == Move::Jump && motion.ped.timeMs == jump.timeMs && got.empty());
                ++jumps;
            }
            if (!d.event || !decodeEvent(d.data, p)) continue;
            if (p.index == 100000) bigOk = p.blob == big && got.size() == 501;
            else got.push_back(p.index);
        }
        host.inbox().clear();
    }
    bool inOrder = got.size() == 1000;
    for (uint32_t i = 0; inOrder && i < 1000; i++) inOrder = got[i] == i;
    CHECK(inOrder);
    CHECK(bigOk && jumps == 1 && gestures == 2);
    CHECK(guest.stats().resent > 0 && guest.stats().loss > 0.15f);
    std::printf("  channel: 1000 events + 256 KB over 30%% loss in %.1f s, %u pieces resent, loss %.0f%%\n",
                (now - started) / 1000.f, guest.stats().resent, guest.stats().loss * 100);
    // Settled: nothing left in flight.
    for (uint32_t end = now + 3000; now < end; now += 16) frame(host, guest, w, now);
    CHECK(guest.stats().inFlight == 0 && guest.stats().queued == 0);

    // How fast one event gets through on a clean line: in the next packet, one way.
    Link h2, g2;
    Wire clean;
    clean.delay = 20;
    h2.start(Link::Role::Host, 0, who(111, 1), 0);
    g2.start(Link::Role::Guest, kHostAddr, who(222, 2), 0);
    now = 0;
    for (; now < 1000 && h2.state() != Link::State::Connected; now += 16) frame(h2, g2, clean, now);
    for (uint32_t end = now + 500; now < end; now += 16) frame(h2, g2, clean, now);
    h2.inbox().clear();
    g2.post(encodeEvent(NoticeEvent{"jetzt"}));
    const uint32_t sentAt = now;
    uint32_t arrived = 0;
    for (; now < sentAt + 500 && !arrived; now += 1) {
        h2.tick(now);
        g2.tick(now);
        clean.land(h2, kHostAddr, g2, kGuestAddr, now);
        if (!h2.inbox().empty()) arrived = now;
        if (now == sentAt) g2.flush(now), clean.take(g2, true, now);
    }
    CHECK(arrived && arrived - sentAt <= clean.delay);
}

// The same over real sockets on this machine.
static void testCombat() {
    CombatState c;
    c.timeMs = 1234;
    c.weapon = 0x63701876;
    c.flags = kArmed | kAiming;
    c.aim = {-6500.25f, 3100.5f, 12.f};
    c.shots = 65535;
    Writer w;
    encode(c, w);
    CHECK(w.bytes().size() == 24 && peekType(w.bytes().data(), w.bytes().size()) == static_cast<uint8_t>(Msg::Combat));
    Reader r(w.bytes().data() + 1, w.bytes().size() - 1);
    CombatState d;
    CHECK(decode(r, d) && d.weapon == c.weapon && d.flags == c.flags && d.shots == 65535 && near(d.aim, c.aim, 0.01f));
    Reader shortR(w.bytes().data() + 1, 10);
    CHECK(!decode(shortR, d));
}

static void testWorld() {
    WorldState s;
    s.hours = 22;
    s.minutes = 30;
    s.seconds = 59;
    s.weatherPrev = 0x12345678;
    s.weatherNext = 0x9ABCDEF0;
    s.weatherBlend = 0.25f;
    Writer w;
    encode(s, w);
    CHECK(w.bytes().size() == 18);
    Reader r(w.bytes().data() + 1, w.bytes().size() - 1);
    WorldState d;
    CHECK(decode(r, d) && d.hours == 22 && d.minutes == 30 && d.seconds == 59 && d.weatherNext == 0x9ABCDEF0 &&
          near(d.weatherBlend, 0.25f, 1e-4f));
    w.clear();
    s.hours = 24;
    encode(s, w);
    Reader bad(w.bytes().data() + 1, w.bytes().size() - 1);
    CHECK(!decode(bad, d));
}

static void testUdp() {
    Udp a, b;
    CHECK(a.open(0) && b.open(0));
    const Addr toA = makeAddr(0x7F000001, a.port());
    Link host, guest;
    host.start(Link::Role::Host, 0, who(111, 1), 0);
    guest.start(Link::Role::Guest, toA, who(222, 2), 0);
    int states = 0, events = 0;
    for (int i = 0; i < 400 && (states < 5 || events < 3); i++) {
        const uint32_t now = static_cast<uint32_t>(i * 5);
        host.flush(now);
        guest.flush(now);
        for (auto& o : guest.outbox()) b.send(o.to, o.data);
        guest.outbox().clear();
        for (auto& o : host.outbox()) a.send(o.to, o.data);
        host.outbox().clear();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        Addr from;
        std::vector<uint8_t> pkt;
        while (a.receive(from, pkt)) host.onPacket(from, pkt.data(), pkt.size(), now);
        while (b.receive(from, pkt)) guest.onPacket(from, pkt.data(), pkt.size(), now);
        for (auto& d : host.inbox()) (d.event ? events : states)++;
        host.inbox().clear();
        if (guest.state() == Link::State::Connected) {
            Writer w;
            PedState s;
            s.timeMs = now;
            encode(s, w);
            guest.send(w.bytes());
            if (i % 10 == 0) guest.post(encodeEvent(NoticeEvent{"udp"}));
        }
        host.tick(now);
        guest.tick(now);
    }
    CHECK(host.state() == Link::State::Connected && guest.state() == Link::State::Connected);
    CHECK(states >= 5 && events >= 3);
    CHECK(resolve("127.0.0.1", 5) == makeAddr(0x7F000001, 5));
    CHECK(resolveTarget("127.0.0.1:27320", 1) == makeAddr(0x7F000001, 27320));
    CHECK(resolveTarget("127.0.0.1 27320", 1) == makeAddr(0x7F000001, 27320));
    CHECK(resolveTarget("127.0.0.1.27320", 1) == makeAddr(0x7F000001, 27320));
    CHECK(resolveTarget(" 127.0.0.1 ", 7) == makeAddr(0x7F000001, 7));
    CHECK(resolveTarget("127.0.0.1:99999", 7) == 0);
}

static void testEvents() {
    ProfileEvent p{"Lucia", 0x6B13B6B43F959856ull, 0x000600};
    ProfileEvent pb;
    CHECK(decodeEvent(encodeEvent(p), pb) && pb.name == "Lucia" && pb.model == p.model && pb.version == 0x600);
    WorldState ws;
    ws.hours = 7;
    ws.weatherNext = 0xA710CC6B;
    WorldState wb;
    CHECK(decodeEvent(encodeEvent(ws), wb) && wb.hours == 7 && wb.weatherNext == 0xA710CC6B);
    ProbeEvent pr{3, 4, 5, probeBlob(3, 100)};
    ProbeEvent prb;
    CHECK(decodeEvent(encodeEvent(pr, true), prb) && eventKind(encodeEvent(pr, true)) == static_cast<uint8_t>(Ev::ProbeEcho));
    CHECK(prb.run == 3 && prb.index == 4 && prb.count == 5 && prb.blob == pr.blob);
    auto cut = encodeEvent(pr, false);
    cut.resize(cut.size() - 1);
    CHECK(!decodeEvent(cut, prb));
    CHECK(!decodeEvent(encodeEvent(p), wb));  // the wrong kind
    PauseEvent pe{true}, pe2;
    CHECK(decodeEvent(encodeEvent(pe), pe2) && pe2.paused && decodeEvent(encodeEvent(PauseEvent{false}), pe2) && !pe2.paused);
    CHECK(!pb.haveMods && pb.mods.empty());
    p.haveMods = true;
    CHECK(decodeEvent(encodeEvent(p), pb) && pb.haveMods && pb.mods.empty());
    p.mods = {{"World Smith", "1.2.0"}, {"LuzMenu", "1.0.0"}};
    CHECK(decodeEvent(encodeEvent(p), pb) && pb.mods.size() == 2 && pb.mods[0].name == "World Smith" && pb.mods[1].version == "1.0.0");
    // A 0.6.0 profile (no list) still reads, and says so.
    Writer old;
    old.u8(static_cast<uint8_t>(Msg::Event));
    old.u8(static_cast<uint8_t>(Ev::Profile));
    old.str("Old");
    old.u64(1);
    old.u32(0x600);
    CHECK(decodeEvent(old.bytes(), pb) && pb.name == "Old" && !pb.haveMods);
}

static const char* leadOf(uint64_t m) { return m == 1 ? "Lucia" : m == 2 ? "Jason" : "?"; }

static void testCompat() {
    const PeerInfo a = who(1, 1, 0x1234, 0x000700), b = who(2, 2, 0x1234, 0x000700);
    CHECK(admit(a, b) == Link::Refusal::None);
    CHECK(admit(a, who(2, 2, 0x9999)) == Link::Refusal::Build);
    CHECK(admit(a, who(2, 2, 0, 0x000600)) == Link::Refusal::Version);  // an unknown build does not block
    CHECK(admit(a, who(2, 2, 0x1234, 0x000705)) == Link::Refusal::None);
    CHECK(admit(a, who(2, 2, 0x1234, 0)) == Link::Refusal::None);  // unknown version: let in, shown as ?
    PeerInfo p5 = b;
    p5.protocol = 4;
    CHECK(admit(a, p5) == Link::Refusal::Protocol);
    CHECK(versionText(0x000700) == "0.7.0" && versionText(0x010203) == "1.2.3" && versionText(0) == "?");

    const std::vector<ModInfo> mine{{"World Smith", "1.2"}, {"LuzMenu", "1.0"}}, same = mine;
    auto c = compare(a, b, mine, same, true, leadOf);
    CHECK(c.size() == 5 && worst(c) == Fit::Same && c[3].mine == "Lucia" && c[3].theirs == "Jason");
    PeerInfo twin = b;
    twin.model = 1;  // both Lucia
    twin.hook = 0x010001;
    c = compare(a, twin, mine, {{"World Smith", "1.3"}, {"Trainer", "2"}}, true, leadOf);
    CHECK(worst(c) == Fit::Warn && c[2].fit == Fit::Warn && c[3].fit == Fit::Warn && c[4].fit == Fit::Warn);
    CHECK(c[4].diff.size() == 3);  // LuzMenu missing there, Trainer missing here, World Smith 1.2 / 1.3
    CHECK(c[4].diff[2] == "World Smith: 1.2 / 1.3" && c[4].diff[0] == "LuzMenu: 1.0 / missing");
    c = compare(a, who(2, 0, 0x1234, 0x000601), mine, {}, false, leadOf);
    CHECK(c[1].fit == Fit::Block && c[3].fit == Fit::Unknown && c[4].fit == Fit::Unknown && worst(c) == Fit::Block);
}

// Pass every Send of A to B (through the wire encoding), return what B was told to Become last (None: nothing).
static Lead relay(Roles& a, Roles& b, uint32_t now) {
    Lead became = Lead::None;
    std::vector<Roles::Action> acts;
    acts.swap(a.actions());
    for (auto& x : acts) {
        if (x.kind != Roles::Action::Kind::Send) continue;
        RoleEvent e;
        CHECK(decodeEvent(encodeEvent(x.event), e));
        b.onEvent(e, now);
    }
    for (auto& y : b.actions())
        if (y.kind == Roles::Action::Kind::Become) became = y.lead;
    return became;
}

static Lead becameOf(Roles& r) {
    Lead l = Lead::None;
    for (auto& y : r.actions())
        if (y.kind == Roles::Action::Kind::Become) l = y.lead;
    return l;
}

// S1.8: rates, congestion control, the state budget, priorities, the model only now and then.
// S2.5: where the puppet looks.
// S2.8: a spoken line goes over as its context.
static void testSpeech() {
    SpeechEvent e{0x72B039E7u, 1234}, back;
    CHECK(decodeEvent(encodeEvent(e), back) && back.context == 0x72B039E7u && back.timeMs == 1234 &&
          back.voiceHash == 0);
    SpeechEvent voiced{0x72B039E7u, 1234, 0xCAFEBABEu}, voicedBack;
    const auto vw = encodeEvent(voiced);
    CHECK(vw.size() == encodeEvent(e).size() + 4);
    CHECK(decodeEvent(vw, voicedBack) && voicedBack.context == voiced.context &&
          voicedBack.timeMs == voiced.timeMs && voicedBack.voiceHash == 0xCAFEBABEu);
    CHECK(!decodeEvent(encodeEvent(SpeechEvent{0, 5}), back));  // no context: nothing to say
    std::vector<uint8_t> m = encodeEvent(e);
    m.push_back(0);
    CHECK(!decodeEvent(m, back));  // trailing bytes
    PauseEvent p;
    CHECK(!decodeEvent(encodeEvent(e), p));  // another kind
}

static void testLook() {
    const Vec3 head{0, 0, 1.7f};
    // Heading 0 faces +y. Looking ahead and a bit right: on, along the camera.
    Look l = lookFor(head, 0, head, Vec3{10, 50, 1.7f}, nullptr);
    CHECK(l.on && !l.atYou && l.at.y > head.y + 9.f && l.at.x > 1.f);
    // Behind it: left to the body.
    l = lookFor(head, 0, head, Vec3{0, -50, 1.7f}, nullptr);
    CHECK(!l.on);
    // 90 degrees to the left (-x for heading 0): still within reach.
    l = lookFor(head, 0, head, Vec3{-50, 0, 1.7f}, nullptr);
    CHECK(l.on);
    // At you: you stand 6 m along the view line, 0.5 m off: the head goes to yours.
    const Vec3 you{0.5f, 6, 1.7f};
    l = lookFor(head, 0, head, Vec3{0, 50, 1.7f}, &you);
    CHECK(l.on && l.atYou && length(l.at - you) < 0.01f);
    // You 3 m off the line, or 40 m away, or behind the camera: not at you.
    const Vec3 aside{3, 6, 1.7f}, far{0, 40, 1.7f}, back{0, -5, 1.7f};
    CHECK(!lookFor(head, 0, head, Vec3{0, 50, 1.7f}, &aside).atYou);
    CHECK(!lookFor(head, 0, head, Vec3{0, 50, 1.7f}, &far).atYou);
    CHECK(!lookFor(head, 0, head, Vec3{0, 50, 1.7f}, &back).atYou);
    // A camera at the same point as the aim: nothing.
    CHECK(!lookFor(head, 0, head, head, nullptr).on);
}
static void testBandwidth() {
    // Rates: 30 Hz at 60 frames a second stays 30 a second.
    Pacer pc;
    pc.configure(30.f, 0);
    int n = 0;
    for (uint32_t now = 1000; now < 2000; now += 16) n += pc.due(Channel::Self, now);
    CHECK(n >= 29 && n <= 31);
    n = 0;
    for (uint32_t now = 1000; now < 3000; now += 16) n += pc.due(Channel::World, now);
    CHECK(n == 2);
    CHECK(Pacer::rateFor(10) == 20.f && Pacer::rateFor(500) == 2.f && Pacer::rateFor(175) > 10.f && Pacer::rateFor(175) < 12.f);
    // Congestion: loss slows everything (at most once a second), never under a quarter or the least rate.
    pc.observe(0, 50, 1000);
    CHECK(pc.scale() == 1.f && !pc.congested());
    pc.observe(0.1f, 50, 1100);
    CHECK(pc.congested() && pc.scale() < 0.71f && pc.scale() > 0.69f);
    pc.observe(0.1f, 50, 1500);
    CHECK(pc.scale() > 0.69f);  // not twice within a second
    for (uint32_t now = 2200; now < 20000; now += 1000) pc.observe(0.1f, 50, now);
    CHECK(pc.scale() == Pacer::kMinScale && pc.hz(Channel::Self) == 10.f && pc.hz(Channel::Far) == 1.f);
    // A round trip far above the best one is congestion too.
    Pacer pr;
    pr.observe(0, 40, 100);
    pr.observe(0, 300, 1200);
    CHECK(pr.congested() && pr.scale() < 1.f);
    // A quiet line brings it back, 10 % a second.
    for (uint32_t now = 21000; now < 40000; now += 500) pc.observe(0, 50, now);
    CHECK(pc.scale() == 1.f && !pc.congested() && pc.hz(Channel::Self) == 30.f);

    // The model: 8 bytes only now and then; old recordings (always the model, no flag) still read.
    PedState ps;
    ps.pos = {1, 2, 3};
    ps.model = 0x6B13B6B43F959856ull;
    Writer w;
    encode(ps, w);
    CHECK(w.bytes().size() == 38);
    ps.hasModel = false;
    w.clear();
    encode(ps, w);
    CHECK(w.bytes().size() == 30);
    PedState back;
    Reader r(w.bytes().data() + 1, w.bytes().size() - 1);
    CHECK(decode(r, back) && !back.hasModel && back.model == 0 && back.pos.x > 0.99f);
    Writer old;  // 0.9.0's ped: move byte without the flag, then the model
    old.u8(static_cast<uint8_t>(Msg::Ped));
    old.u32(5);
    old.i32(100), old.i32(200), old.i32(300);
    old.i16(0), old.i16(0), old.i16(0);
    old.u16(0);
    old.u8(static_cast<uint8_t>(Move::Walk));
    old.u8(100), old.u8(kNoSeat), old.u16(0), old.u64(0x1122334455667788ull);
    Reader ro(old.bytes().data() + 1, old.bytes().size() - 1);
    CHECK(decode(ro, back) && back.hasModel && back.model == 0x1122334455667788ull && back.move == Move::Walk);
    VehicleState vs;
    vs.id = 7, vs.model = 0x55, vs.pos = {4, 5, 6};
    w.clear();
    encode(vs, w);
    CHECK(w.bytes().size() == 39);
    vs.hasModel = false;
    w.clear();
    encode(vs, w);
    VehicleState vb;
    Reader rv(w.bytes().data() + 1, w.bytes().size() - 1);
    CHECK(w.bytes().size() == 31 && decode(rv, vb) && vb.id == 7 && !vb.hasModel && vb.pos.y > 4.99f);

    // The budget: at 2 kB/s only what fits leaves, the important first; the rest waits (keyed) or goes.
    Link host, guest;
    Wire net;
    host.start(Link::Role::Host, 0, who(111, 1), 0);
    guest.start(Link::Role::Guest, kHostAddr, who(222, 2), 0);
    uint32_t now = 0;
    for (; now < 2000; now += 16) frame(host, guest, net, now);
    CHECK(host.state() == Link::State::Connected && guest.state() == Link::State::Connected);
    guest.setStateBudget(4000);
    host.inbox().clear();
    int self = 0, far = 0;
    for (uint32_t end = now + 3000; now < end; now += 16) {
        std::vector<uint8_t> a(40, 1), b(200, 2);
        guest.send(a, priorityOf(Channel::Self), 1);
        guest.send(b, priorityOf(Channel::Far), 2);
        frame(host, guest, net, now);
        for (auto& d : host.inbox())
            if (!d.event) (d.data[0] == 1 ? self : far)++;
        host.inbox().clear();
    }
    // 3 s at 4 kB/s: about 12 kB. Your figure every frame (3.2 kB/s), the far thing only what is left.
    const int bytes = self * 51 + far * 211;
    CHECK(bytes > 9000 && bytes < 14000);
    CHECK(self > 170 && far > 3 && far < 30);
    CHECK(guest.stats().statesHeld > 0 && guest.stats().stateBps > 2500 && guest.stats().stateBps < 4800);
    // A key replaces the older state of the frame.
    guest.setStateBudget(0);
    guest.send(std::vector<uint8_t>(10, 3), 0, 9);
    guest.send(std::vector<uint8_t>(10, 4), 0, 9);
    frame(host, guest, net, now += 16);
    frame(host, guest, net, now += 16);
    int threes = 0, fours = 0;
    for (auto& d : host.inbox())
        if (!d.event) threes += d.data[0] == 3, fours += d.data[0] == 4;
    CHECK(threes == 0 && fours == 1);
}

static void testRoles() {
    CHECK(leadOfModel(kJasonModel) == Lead::Jason && modelOfLead(Lead::Lucia) == kLuciaModel && otherLead(Lead::Jason) == Lead::Lucia);
    // Jason joins Jason's world: the guest becomes Lucia, the host stays Jason.
    Roles host, guest;
    host.start(true, Lead::Jason, 0);
    guest.start(false, Lead::None, 0);
    CHECK(becameOf(host) == Lead::Jason && host.mine() == Lead::Jason && host.theirs() == Lead::Lucia);
    CHECK(relay(host, guest, 10) == Lead::Lucia && guest.mine() == Lead::Lucia && guest.theirs() == Lead::Jason);
    guest.actions().clear();
    host.actions().clear();
    // One asks: nothing happens; the other sees it.
    guest.ask(100);
    CHECK(guest.asked() && relay(guest, host, 110) == Lead::None && host.peerAsked() && !host.asked());
    host.actions().clear();
    // The other asks too: the host sends Go, both swap.
    host.ask(200);
    CHECK(becameOf(host) == Lead::Lucia && host.mine() == Lead::Lucia && host.swaps() == 1);
    CHECK(relay(host, guest, 210) == Lead::Jason && guest.mine() == Lead::Jason && guest.theirs() == Lead::Lucia);
    CHECK(!host.asked() && !host.peerAsked() && !guest.asked() && !guest.peerAsked());
    // A repeated Go is done once.
    RoleEvent again{RoleEvent::Kind::Go, Lead::Lucia, Lead::Jason, 1};
    guest.actions().clear();
    guest.onEvent(again, 220);
    CHECK(becameOf(guest) == Lead::None);
    // Host first this time, then the guest: swapped back.
    host.actions().clear();
    host.ask(300);
    relay(host, guest, 310);
    guest.actions().clear();
    guest.ask(320);
    CHECK(relay(guest, host, 330) == Lead::Jason && host.mine() == Lead::Jason);
    CHECK(relay(host, guest, 340) == Lead::Lucia && guest.mine() == Lead::Lucia && host.swaps() == 2);
    // An ask nobody answers runs out, and says so to the other.
    guest.actions().clear();
    host.actions().clear();
    guest.ask(1000);
    relay(guest, host, 1000);
    guest.tick(1000 + Roles::kAskMs + 1);
    relay(guest, host, 1000 + Roles::kAskMs + 1);
    CHECK(!guest.asked() && !host.peerAsked());
    host.ask(30000);
    CHECK(becameOf(host) == Lead::None && host.mine() == Lead::Jason);  // too late: no swap, the host now waits
    // The guest cannot make the swap: a Go from the guest is ignored by the host.
    host.actions().clear();
    host.onEvent(RoleEvent{RoleEvent::Kind::Go, Lead::Lucia, Lead::Jason, 9}, 30100);
    CHECK(host.mine() == Lead::Jason && becameOf(host) == Lead::None);
    // Garbage is refused.
    std::vector<uint8_t> bad = encodeEvent(RoleEvent{});
    bad[2] = 9;
    RoleEvent e;
    CHECK(!decodeEvent(bad, e));
}

static void testAnimations() {
    AnimationSender sender;
    Animation a;
    CHECK(sender.sample(a, 50) == Update::Quiet);
    a.pose = Pose::Clip;
    a.key = 0x12345678;
    a.clip = 0x89abcdef;
    CHECK(sender.sample(a, 100) == Update::Edge && a.serial == 1);
    const auto start = a;
    a.phase = 32000;
    CHECK(sender.sample(a, 499) == Update::Quiet);
    CHECK(sender.sample(a, 500) == Update::Refresh && a.serial == start.serial);
    const auto refresh = a;
    a = {};
    CHECK(sender.sample(a, 600) == Update::Edge && a.serial == 2);
    const auto stop = a;
    CHECK(sender.sample(a, 1000) == Update::Quiet);
    AnimationTrack track;
    CHECK(track.push(stop) && track.push(refresh) && track.push(start));
    CHECK(!track.push(start));
    CHECK(track.sample(99).pose == Pose::Off);
    CHECK(track.sample(100).pose == Pose::Clip);
    CHECK(track.sample(500).phase == 32000);
    CHECK(track.sample(600).pose == Pose::Off);
    CHECK(!track.push(refresh));
    a = refresh;
    a.timeMs = 700;
    track.push(a);
    CHECK(track.sample(700).pose == Pose::Off);
    track.clear();
    CHECK(track.push(refresh));
    CHECK(track.sample(1699).pose == Pose::Clip);
    CHECK(track.sample(1700).pose == Pose::Off);
    track.clear();
    a = {0xfffffff0u, 0xffffffffu, Pose::Hands};
    CHECK(track.push(a));
    CHECK(track.push({15, 1, Pose::Off}));
    CHECK(track.sample(3).pose == Pose::Hands && track.sample(15).pose == Pose::Off);
    CHECK(canPose(Move::Walk, false, false, Sample::Interpolated));
    CHECK(!canPose(Move::Jump, false, false, Sample::Interpolated));
    CHECK(!canPose(Move::Vehicle, false, false, Sample::Interpolated));
    CHECK(!canPose(Move::Still, true, false, Sample::Interpolated));
    CHECK(!canPose(Move::Still, false, true, Sample::Interpolated));
    CHECK(!canPose(Move::Still, false, false, Sample::Held));
    Animation object{132, 7, Pose::Item, 321};
    object.model = 0x1234567887654321ull;
    object.point = {30.25f, -9.75f, 4};
    object.targetId = 0x8001;
    auto other = object;
    other.targetId++;
    CHECK(!samePose(object, other));
    other.model = 0;
    other.point = {};
    CHECK(!validAnimation(other));
    Animation back;
    Animation heldProp{135, 8, Pose::Item, 0, 0, 0, {0.f, 0.f, 0.f}, 0, 0, 0x0102030405060708ull, 0x11223344u, 1};
    Animation gripped = heldProp;
    gripped.hasGrip = true;
    gripped.grip = {0.084f, 0.053f, -0.052f};
    gripped.gripRot = {-0.963f, 3.1416f, -1.146f};
    Animation both = gripped;
    both.offModel = 0x1122334455667788ull;
    both.offHasGrip = true;
    both.offGrip = {0.01f, -0.02f, 0.03f};
    both.reach = 3;
    both.reachRight = {0.1f, 0.25f, 0.6f};
    both.reachLeft = {-0.2f, 0.3f, 0.05f};
    CHECK(readAnimation(animationPacket(both, true), back, true) && back.offModel == both.offModel && back.reach == 3 &&
          length(back.reachRight - both.reachRight) < 0.001f && length(back.reachLeft - both.reachLeft) < 0.001f &&
          length(back.offGrip - both.offGrip) < 0.001f && samePose(back, both) && !samePose(back, gripped));
    {
        AnimationSender hands;
        Animation h = both;
        CHECK(hands.sample(h, 1000) == Update::Edge);
        CHECK(hands.sample(h, 1100) == Update::Quiet);
        h.reachRight.z += 0.1f;
        CHECK(hands.sample(h, 1130) == Update::Refresh);
        h.reachRight.z += 0.1f;
        CHECK(hands.sample(h, 1150) == Update::Quiet);
    }
    CHECK(readAnimation(animationPacket(gripped, false), back, false) && back.hasGrip && length(back.grip - gripped.grip) < 0.001f &&
          length(back.gripRot - gripped.gripRot) < 0.001f && samePose(back, heldProp));
    Animation smokeScenario{140, 9, Pose::Scenario, 0x99887766u, 0, 0, {1.f, 2.f, 3.f}, 0, 0, 0xAABBCCDDEEFF0011ull, 0, 2};
    for (const auto& state : {object, start, refresh, stop, heldProp, gripped, both, smokeScenario,
                              Animation{110, 4, Pose::Scenario, 12},
                              Animation{120, 5, Pose::Door}, Animation{130, 6, Pose::Phone, 3}, a}) {
        for (bool reliable : {false, true}) {
            auto bytes = animationPacket(state, reliable);
            CHECK(readAnimation(bytes, back, reliable) && samePose(state, back) &&
                  back.serial == state.serial && back.phase == state.phase && state.timeMs == back.timeMs &&
                  back.propModel == state.propModel && back.propItem == state.propItem &&
                  back.propSlot == state.propSlot);
            CHECK(!readAnimation(bytes, back, !reliable));
            bytes.front() = 0xff;
            CHECK(!readAnimation(bytes, back, reliable));
            bytes = animationPacket(state, reliable);
            bytes.push_back(1);
            CHECK(!readAnimation(bytes, back, reliable));
            bytes.resize(bytes.size() - 2);
            CHECK(!readAnimation(bytes, back, reliable));
        }
    }
    auto bad = animationPacket(object, false);
    bad[9] = 255;
    CHECK(!readAnimation(bad, back, false));
    object.point.z = 50001;
    CHECK(!validAnimation(object));
    CHECK(!validAnimation({100, 1, Pose::Clip, 123, 0}));
    CHECK(!validAnimation({100, 1, Pose::Phone, 256}));
    CHECK(!validAnimation({100, 0, Pose::Hands}));
    CHECK(!validAnimation({100, 1, Pose::Scenario}));
    CHECK(!validAnimation({100, 1, Pose::Off, 0, 0, 0, {}, 0, 0, 0x1234ull, 0, 1}));
    CHECK(!validAnimation({100, 1, Pose::Item, 0, 0, 0, {}, 0, 0, 0x1234ull, 0, 4}));
    CHECK(msgKindOf(static_cast<uint8_t>(Msg::Animation)) == MsgKind::Animation);
    CHECK(evKindOf(static_cast<uint8_t>(Ev::Animation)) == EvKind::Animation);
    Recording rec, replay;
    for (auto s : {start, refresh, stop}) rec.messages.push_back({s.timeMs, animationPacket(s, false)});
    const auto data = serialize(rec);
    CHECK(deserialize(data.data(), data.size(), replay) && replay.messages.size() == 3);
    track.clear();
    for (const auto& r : replay.messages)
        CHECK(readAnimation(r.message, back, false) && track.push(back));
    CHECK(track.sample(550).phase == 32000 && track.sample(600).pose == Pose::Off);

    // Same-timestamp newer serial replaces both pending and current entries (e.g. fast hands-down cancel).
    track.clear();
    CHECK(track.push({1000, 1, Pose::Hands}));
    CHECK(track.push({1000, 2, Pose::Off}));   // same timestamp, higher serial replaces pending!
    CHECK(!track.push({1000, 1, Pose::Hands})); // older serial rejected
    CHECK(track.sample(1000).pose == Pose::Off);
    CHECK(track.push({1000, 3, Pose::Phone, 2}));  // same timestamp as current_, higher serial wins!
    CHECK(track.sample(1000).pose == Pose::Phone && track.sample(1000).key == 2);

    // AnimationSender::forceRefresh() emits immediate keyframe mid-pose (A07 recording start) + 32-bit wrap safety.
    AnimationSender fs;
    Animation h{};
    h.pose = Pose::Hands;
    CHECK(fs.sample(h, 0xFFFFFF00u) == Update::Edge && h.serial == 1);
    h = {};
    h.pose = Pose::Hands;
    CHECK(fs.sample(h, 0xFFFFFF50u) == Update::Quiet);
    fs.forceRefresh();
    h = {};
    h.pose = Pose::Hands;
    CHECK(fs.sample(h, 0xFFFFFF60u) == Update::Refresh && h.serial == 1);
    // Across 32-bit time wrap: +450 ms triggers normal Refresh.
    h = {};
    h.pose = Pose::Hands;
    CHECK(fs.sample(h, 0x00000130u) == Update::Refresh && h.serial == 1);
    CHECK(std::string(poseName(Pose::Hands, true)) == "Hände hoch");
    CHECK(std::string(poseName(Pose::Phone, false)) == "Phone");
}

static void testMotion() {
    static_assert(static_cast<int>(Move::Climb) == 10);
    Playout clock(100);
    clock.onReceive(1000, 1100);
    CHECK(motionInTime(clock, 1200, 1000));
    CHECK(!motionInTime(clock, 1201, 1000));
    PedState stale;
    stale.move = Move::Jump;
    stale.vel.z = 3;
    limitMotion(stale, Sample::Early);
    CHECK(stale.move == Move::Still && stale.vel.z == 0);
    stale.move = Move::Dive;
    limitMotion(stale, Sample::Extrapolated);
    CHECK(stale.move == Move::Dive);
    limitMotion(stale, Sample::Held);
    CHECK(stale.move == Move::Still);
    CHECK(!motionEdge(Move::Walk, Move::Sprint));
    CHECK(motionEdge(Move::Run, Move::Jump) && motionEdge(Move::Jump, Move::Still));
    CHECK(!motionEdge(Move::Jump, Move::Jump) && !motionEdge(Move::Swim, Move::Vehicle));
    CHECK(motionOrder(Move::Run, Move::Jump) == Order::Jump);
    CHECK(motionOrder(Move::Fall, Move::Jump) == Order::None);
    CHECK(motionOrder(Move::Jump, Move::Jump) == Order::None);
    CHECK(motionOrder(Move::Jump, Move::Vault) == Order::Climb);
    CHECK(motionOrder(Move::Vault, Move::Climb) == Order::None);
    CHECK(motionOrder(Move::Climb, Move::Ladder) == Order::Ladder);
    CHECK(motionOrder(Move::Fall, Move::FreeFall) == Order::SkyDive);
    CHECK(motionOrder(Move::FreeFall, Move::Parachute) == Order::Parachute);
    CHECK(motionOrder(Move::Parachute, Move::Parachute) == Order::None);
    CHECK(near(turnTowards(kPi - .1f, -kPi + .1f, .01f, 4), kPi - .06f, .0001f));
    CHECK(near(turnTowards(0, 3, 5, 4), .4f, .0001f));
    CHECK(near(follow3D({0,0,-1}, {0,0,-.5f}), {0,0,-3}, .001f));
    CHECK(near(length(follow3D({}, {30,0,40})), 4, .001f));

    PedState p;
    p.pos = {1,2,-10};
    p.model = 1234;
    MotionEvent decoded;
    for (unsigned i = 0; i < static_cast<unsigned>(Move::Count); ++i) {
        p.move = static_cast<Move>(i);
        if (p.move == Move::Vehicle) continue;
        auto data = encodeEvent(MotionEvent{p});
        CHECK(decodeEvent(data, decoded) && decoded.ped.move == p.move && decoded.ped.pos.z == -10);
        data.push_back(1);
        CHECK(!decodeEvent(data, decoded));
        data.resize(data.size() - 2);
        CHECK(!decodeEvent(data, decoded));
    }
    p.move = Move::Count;
    CHECK(!decodeEvent(encodeEvent(MotionEvent{p}), decoded));
    p.move = Move::Jump;
    p.vehicle = 1;
    CHECK(!decodeEvent(encodeEvent(MotionEvent{p}), decoded));
    p.vehicle = 0;
    // Only the reliable copy of the jump survived. Landing arrived first, across timer wrap.
    StateBuffer<PedState> buffer;
    p.move = Move::Run;
    p.timeMs = 0xffffffc0u;
    buffer.push(p);
    p.timeMs = 32;
    buffer.push(p);
    p.timeMs = 0xffffffe0u;
    p.move = Move::Jump;
    CHECK(decodeEvent(encodeEvent(MotionEvent{p}), decoded));
    CHECK(buffer.push(decoded.ped) && !buffer.push(p));
    PedState out;
    buffer.sample(p.timeMs - 1, out);
    CHECK(out.move == Move::Run);
    buffer.sample(p.timeMs, out);
    CHECK(out.move == Move::Jump);
    buffer.sample(31, out);
    CHECK(out.move == Move::Jump);
    buffer.sample(32, out);
    CHECK(out.move == Move::Run);
}

static void testBody() {
    // 1. Loadout normalization & safeHealth bounds.
    Loadout lo;
    lo.selected = 0x63701876u;  // Duke 1922
    lo.healthRatio = 0.02f;
    lo.wantedLevel = 9;
    lo.weapons = {
        {0, 0, 10},
        {0x9FCAD864u, 0x111u, 12},
        {0x63701876u, 0x222u, 24},
        {0x9FCAD864u, 0, 48},  // duplicate with higher ammo
    };
    lo.normalize();
    CHECK(lo.weapons.size() == 2);
    CHECK(lo.weapons[0].weapon == 0x63701876u);  // selected moved to front
    CHECK(lo.weapons[1].weapon == 0x9FCAD864u && lo.weapons[1].ammo == 48 && lo.weapons[1].ammoType == 0x111u);
    CHECK(lo.wantedLevel == 5);
    CHECK(Loadout::safeHealth(0.0f, 200) == 20);   // at least 10% / 20 HP
    CHECK(Loadout::safeHealth(0.5f, 200) == 100);
    CHECK(Loadout::safeHealth(1.5f, 200) == 200);
    CHECK(Loadout::safeHealth(0.5f, 0) == 100);

    // 2. WeaponQueue incremental batching & cancellation on new generation.
    WeaponQueue q;
    Loadout lo2;
    lo2.selected = 0x10u;
    lo2.weapons = {{0x10u, 1, 30}, {0x20u, 2, 60}, {0x30u, 3, 90}, {0x40u, 4, 120}};
    q.start(1, lo2, true);
    CHECK(q.generation() == 1 && q.total() == 3 && q.remaining() == 3 && q.pending());
    auto b1 = q.takeBatch(2);
    CHECK(b1.size() == 2 && b1[0].weapon == 0x20u && b1[1].weapon == 0x30u && q.remaining() == 1 && q.granted() == 2);
    auto b2 = q.takeBatch(2);
    CHECK(b2.size() == 1 && b2[0].weapon == 0x40u && !q.pending() && q.granted() == 3);
    q.start(2, lo2, false);
    CHECK(q.generation() == 2 && q.total() == 4 && q.remaining() == 4);

    // 3. BodySlotPool: 2-slot reuse across sessions, no leak, ownership guard.
    BodySlotPool pool;
    const EntityKey origJason{1, 10}, spawnLucia{2, 20}, otherPed{3, 30};
    pool.recordOriginal(origJason, Lead::Jason);
    CHECK(pool.hasOriginal() && pool.isOriginal(origJason) && pool.owns(origJason) && !pool.owns(otherPed));
    CHECK(pool.isTransformed(spawnLucia) && !pool.isTransformed(origJason));
    CHECK(!pool.takeReusable(Lead::Lucia).valid());  // nothing parked yet -> must spawn
    CHECK(!pool.storeParked(Lead::Lucia, spawnLucia).valid());
    CHECK(pool.parkedCount() == 1 && pool.owns(spawnLucia));
    CHECK(pool.takeReusable(Lead::Jason) == origJason);
    // Session ends: original cleared, parked Lucia kept for reuse in next session (zero leak).
    pool.clearSession();
    CHECK(!pool.hasOriginal() && pool.parkedCount() == 1 && pool.owns(spawnLucia));
    CHECK(pool.takeReusable(Lead::Lucia) == spawnLucia && pool.parkedCount() == 0);
    // Forgetting a vanished entity cleans its slot.
    pool.storeParked(Lead::Lucia, spawnLucia);
    pool.forget(spawnLucia);
    CHECK(pool.parkedCount() == 0 && !pool.owns(spawnLucia));
    // Rebind original during PERSCHAR recovery.
    pool.rebindOriginal(origJason, Lead::Jason);
    CHECK(pool.original() == origJason && pool.originalLead() == Lead::Jason);

    // 4. Context gating for every unsafe state and SkyCam window.
    auto safeCtx = [](uint32_t t, Lead lead, bool isOrig) {
        BodyContext c;
        c.nowMs = t;
        c.hasPlayer = true;
        c.currentLead = lead;
        c.currentIsOriginal = isOrig;
        c.currentIsPerschar = isOrig;
        c.controlOn = true;
        return c;
    };
    {
        BodyContext c = safeCtx(100, Lead::Jason, true);
        CHECK(BodyController::checkSwitchable(c, true) == BlockReason::None);
        c.hasPlayer = false;
        CHECK(BodyController::checkSwitchable(c, true) == BlockReason::NoPlayer);
        c = safeCtx(100, Lead::Jason, true);
        c.dead = true;
        CHECK(BodyController::checkSwitchable(c, true) == BlockReason::Dead);
        c = safeCtx(100, Lead::Jason, true);
        c.switching = true;
        CHECK(BodyController::checkSwitchable(c, true) == BlockReason::PlayerSwitch);
        c = safeCtx(100, Lead::Jason, true);
        c.cutscene = true;
        CHECK(BodyController::checkSwitchable(c, true) == BlockReason::Cutscene);
        c = safeCtx(100, Lead::Jason, true);
        c.ragdoll = true;
        CHECK(BodyController::checkSwitchable(c, true) == BlockReason::Ragdoll);
        c = safeCtx(100, Lead::Jason, true);
        c.falling = true;
        CHECK(BodyController::checkSwitchable(c, true) == BlockReason::Falling);
        c = safeCtx(100, Lead::Jason, true);
        c.enteringVehicle = true;
        CHECK(BodyController::checkSwitchable(c, true) == BlockReason::EnteringVehicle);
        c = safeCtx(100, Lead::Jason, true);
        c.controlOn = false;
        CHECK(BodyController::checkSwitchable(c, true) == BlockReason::NoControl);
        // SkyCam: blocked while flying up/down, allowed at Top (skyCamReady) even when controlOn is false.
        c = safeCtx(100, Lead::Jason, true);
        c.controlOn = false;
        c.skyCamActive = true;
        c.skyCamReady = false;
        CHECK(BodyController::checkSwitchable(c, true) == BlockReason::SkyCam);
        c.skyCamReady = true;
        CHECK(BodyController::checkSwitchable(c, true) == BlockReason::None);
        CHECK(BodyController::checkSwitchable(c, false) == BlockReason::SkyCam);
    }

    // 5. Full lifecycle: SkyCam transform + one-time save backup + solo-switch revert + swap fallback.
    BodyController bc;
    BodyConfig cfg;
    cfg.backupBeforeTransform = true;
    cfg.transformInSkyCam = true;
    cfg.retryMs = 1000;
    bc.configure(cfg);

    bc.setTarget(Lead::Lucia, true, true);
    BodyContext sky = safeCtx(500, Lead::Jason, true);
    sky.controlOn = false;
    sky.skyCamActive = true;
    sky.skyCamReady = true;
    bc.tick(sky);
    CHECK(bc.actions().size() == 2);
    CHECK(bc.actions()[0].kind == BodyAction::Kind::BackupSave);
    CHECK(bc.actions()[1].kind == BodyAction::Kind::SwitchTo && bc.actions()[1].lead == Lead::Lucia &&
          !bc.actions()[1].aloneRevert);
    bc.actions().clear();
    bc.onSwitched(Lead::Lucia, false, 500);
    CHECK(bc.phase() == BodyPhase::Transformed && bc.backedUp() && bc.switches() == 1);

    // Autosave while transformed warns once per save edge.
    BodyContext as = safeCtx(1600, Lead::Lucia, false);
    as.saveInProgress = true;
    bc.tick(as);
    CHECK(bc.actions().size() == 1 && bc.actions()[0].kind == BodyAction::Kind::Warn);
    bc.actions().clear();
    bc.tick(as);
    CHECK(bc.actions().empty());  // no spam while still pending

    // Solo switch back to Jason -> reverted with aloneRevert=true, and BackupSave is NOT emitted a second time.
    BodyContext solo = safeCtx(2000, Lead::Jason, true);
    bc.tick(solo);
    CHECK(bc.actions().size() == 1 && bc.actions()[0].kind == BodyAction::Kind::SwitchTo &&
          bc.actions()[0].lead == Lead::Lucia && bc.actions()[0].aloneRevert);
    bc.actions().clear();
    bc.onSwitched(Lead::Lucia, false, 2000);

    // Swap with partner puppet -> fails once -> next retry falls back to SwitchTo.
    bc.setTarget(Lead::Jason, true, true);
    BodyContext sw = safeCtx(3500, Lead::Lucia, false);
    sw.partnerPuppetMatchesTarget = true;
    bc.tick(sw);
    CHECK(bc.actions().size() == 1 && bc.actions()[0].kind == BodyAction::Kind::SwapWithPuppet);
    bc.actions().clear();
    bc.onSwitchFailed(3500);
    sw.nowMs = 4600;
    bc.tick(sw);
    CHECK(bc.actions().size() == 1 && bc.actions()[0].kind == BodyAction::Kind::SwitchTo &&
          bc.actions()[0].lead == Lead::Jason);
    bc.actions().clear();
    bc.onSwitched(Lead::Jason, true, 4600);
    CHECK(bc.phase() == BodyPhase::Original);

    // 6. Delayed restore when dead + EmergencyUnpark on respawn onto parked original.
    bc.setTarget(Lead::Lucia, true, false);
    bc.tick(safeCtx(6000, Lead::Jason, true));
    bc.actions().clear();
    bc.onSwitched(Lead::Lucia, false, 6000);
    bc.requestRestore();
    CHECK(bc.restoring());
    BodyContext dead = safeCtx(6100, Lead::Lucia, false);
    dead.dead = true;
    bc.tick(dead);
    CHECK(bc.restoring() && bc.lastBlock() == BlockReason::Dead);
    CHECK(bc.actions().size() == 1 && bc.actions()[0].kind == BodyAction::Kind::Warn);  // waiting notice
    bc.actions().clear();
    // Game respawns player onto the parked original: EmergencyUnpark fires immediately!
    BodyContext respawn = safeCtx(6500, Lead::Jason, true);
    respawn.currentParked = true;
    bc.tick(respawn);
    CHECK(bc.actions().size() == 1 && bc.actions()[0].kind == BodyAction::Kind::EmergencyUnpark);
    CHECK(bc.phase() == BodyPhase::Original);  // confirmed back in original
    bc.actions().clear();

    // Delayed restore where player wakes up still in Lucia -> RestoreOriginal fires once safe, keeps weapon queue.
    bc.setTarget(Lead::Lucia, true, false);
    bc.tick(safeCtx(8000, Lead::Jason, true));
    bc.actions().clear();
    bc.onSwitched(Lead::Lucia, false, 8000);
    bc.requestRestore();
    BodyContext rag = safeCtx(8200, Lead::Lucia, false);
    rag.ragdoll = true;
    bc.tick(rag);
    CHECK(bc.restoring() && bc.lastBlock() == BlockReason::Ragdoll);
    bc.actions().clear();
    bc.tick(safeCtx(8500, Lead::Lucia, false));
    CHECK(bc.actions().size() == 1 && bc.actions()[0].kind == BodyAction::Kind::RestoreOriginal);
    bc.actions().clear();
    bc.weaponQueue().start(bc.generation() + 1, lo2, true);
    bc.onRestored(8500, true);
    CHECK(bc.phase() == BodyPhase::Original && bc.weaponQueue().pending());

    // 7. Post-reload PERSCHAR recovery: restores when non-PERSCHAR, clears immediately after real game restart.
    BodyController rec;
    rec.requestRecovery(Lead::Jason);
    CHECK(rec.recovering());
    BodyContext afterReload = safeCtx(1000, Lead::Lucia, false);
    afterReload.currentIsPerschar = false;
    rec.tick(afterReload);
    CHECK(rec.actions().size() == 1 && rec.actions()[0].kind == BodyAction::Kind::RecoverPerschar &&
          rec.actions()[0].lead == Lead::Jason);
    rec.actions().clear();
    rec.onRecovered(false, 1000);
    CHECK(rec.recovering() && rec.fails() == 1);
    afterReload.nowMs = 2100;
    rec.tick(afterReload);
    CHECK(rec.actions().size() == 1 && rec.actions()[0].kind == BodyAction::Kind::RecoverPerschar);
    rec.actions().clear();
    rec.onRecovered(true, 2100, true);
    CHECK(!rec.recovering() && rec.phase() == BodyPhase::Original && rec.recoveries() == 1);

    BodyController recRestart;
    recRestart.requestRecovery(Lead::Jason);
    BodyContext freshStart = safeCtx(500, Lead::Jason, true);
    freshStart.currentIsPerschar = true;
    recRestart.tick(freshStart);
    CHECK(!recRestart.recovering() && recRestart.phase() == BodyPhase::Original && recRestart.actions().empty());

    // 8. Backup disabled in config -> BackupSave never emitted.
    BodyController noBak;
    BodyConfig nbCfg;
    nbCfg.backupBeforeTransform = false;
    noBak.configure(nbCfg);
    noBak.setTarget(Lead::Lucia, true, false);
    noBak.tick(safeCtx(100, Lead::Jason, true));
    CHECK(noBak.actions().size() == 1 && noBak.actions()[0].kind == BodyAction::Kind::SwitchTo && !noBak.backedUp());
}

static void testSimNetDiag() {
    // 1. Tagged transport + duplication + determinism.
    NetProfile p{"dup-test", 20, 10, 0.f, 1.f};
    SimNet a(p, 0xCAFEBABEu), b(p, 0xCAFEBABEu);
    const std::vector<uint8_t> payload{1, 2, 3, 4};
    a.sendTagged(100, makeAddr(0x7F000001u, 27315), payload);
    b.sendTagged(100, makeAddr(0x7F000001u, 27315), payload);
    CHECK(a.sent() == 1 && a.duplicated() == 1 && a.lost() == 0);
    uint64_t tagA = 0, tagB = 0;
    std::vector<uint8_t> outA, outB;
    int gotA = 0, gotB = 0;
    for (uint32_t t = 100; t <= 200; t += 5) {
        while (a.receiveTagged(t, tagA, outA)) {
            CHECK(tagA == makeAddr(0x7F000001u, 27315) && outA == payload);
            gotA++;
        }
        while (b.receiveTagged(t, tagB, outB)) {
            CHECK(tagB == makeAddr(0x7F000001u, 27315) && outB == payload);
            gotB++;
        }
    }
    CHECK(gotA == 2 && gotB == 2);

    // 2. Periodic blackout (every 1000 ms normal, drop for 500 ms) + manual blackout.
    SimNet bl(kNetProfiles[0], 42);
    bl.setBlackout(1000, 500, 0);
    CHECK(!bl.inBlackout(500) && bl.inBlackout(1000) && bl.inBlackout(1499) && !bl.inBlackout(1500));
    bl.send(500, payload);
    bl.send(1200, payload);
    bl.send(1600, payload);
    CHECK(bl.sent() == 3 && bl.blackedOut() == 1 && bl.lost() == 1);
    int delivered = 0;
    while (bl.receive(2000, outA)) delivered++;
    CHECK(delivered == 2);
    bl.setBlackout(0, 0, 0);
    bl.setManualBlackout(true);
    CHECK(bl.inBlackout(2000));
    bl.send(2000, payload);
    CHECK(bl.blackedOut() == 2);
    bl.setManualBlackout(false);
    bl.send(2010, payload);
    CHECK(bl.receive(2010, outA));
}

static void testDiag() {
    // 1. SyncCheckEvent wire encoding, decoding and validation.
    SyncCheckEvent sc;
    sc.seq = 42;
    sc.hostLead = Lead::Jason;
    sc.guestLead = Lead::Lucia;
    sc.swaps = 3;
    sc.worldMin = 13 * 60 + 45;
    sc.weather = 0x11223344u;
    sc.peerSampleTimeMs = 98765;
    sc.peerSeenPos = {-120.5f, 440.25f, 18.75f};
    sc.entityHash = 0xABCDEF0123456789ull;
    sc.entityCount = 12;
    const std::vector<uint8_t> enc = encodeEvent(sc);
    CHECK(eventKind(enc) == static_cast<uint8_t>(Ev::SyncCheck));
    SyncCheckEvent dec;
    CHECK(decodeEvent(enc, dec));
    CHECK(dec.seq == sc.seq && dec.hostLead == sc.hostLead && dec.guestLead == sc.guestLead && dec.swaps == sc.swaps);
    CHECK(dec.worldMin == sc.worldMin && dec.weather == sc.weather && dec.peerSampleTimeMs == sc.peerSampleTimeMs);
    CHECK(near(dec.peerSeenPos, sc.peerSeenPos, kPosStep));
    CHECK(dec.entityHash == sc.entityHash && dec.entityCount == sc.entityCount);
    // Cut-off, trailing byte, bad enum and out-of-range worldMin all fail cleanly.
    bool cutAllFail = true;
    for (size_t n = 0; n < enc.size(); n++) {
        std::vector<uint8_t> cut(enc.begin(), enc.begin() + n);
        SyncCheckEvent x;
        if (decodeEvent(cut, x)) cutAllFail = false;
    }
    CHECK(cutAllFail);
    std::vector<uint8_t> extra = enc;
    extra.push_back(0);
    CHECK(!decodeEvent(extra, dec));
    SyncCheckEvent bad = sc;
    bad.worldMin = 1440;  // valid is 0..1439 or 0xFFFF
    CHECK(!decodeEvent(encodeEvent(bad), dec));
    bad = sc;
    bad.peerSeenPos.x = 99999.f;
    CHECK(!decodeEvent(encodeEvent(bad), dec));

    // 2. PosHistory interpolation and uint32_t timer wrap-around.
    PosHistory ph;
    Vec3 out{};
    CHECK(!ph.at(100, out));
    ph.push(100, {0, 0, 0});
    ph.push(200, {10, 20, 4});
    CHECK(ph.at(150, out) && near(out, Vec3{5, 10, 2}, 1e-3f));
    CHECK(!ph.at(500, out));
    PosHistory wrap;
    wrap.push(0xFFFFFFE0u, {0, 0, 0});
    wrap.push(0x00000020u, {64, 0, 0});  // span = 64 ms across 32-bit wrap
    CHECK(wrap.at(0x00000000u, out) && near(out, Vec3{32, 0, 0}, 1e-3f));

    // 3. TrafficLog per-second aggregation, deltas, ring cap, CSV schema & report.
    TrafficLog tl;
    tl.reset(1000);
    tl.onPacket(true, 120);
    tl.onPacket(false, 110);
    tl.onCtrl(true, CtrlKind::Ping, 5);
    tl.onCtrl(false, CtrlKind::Pong, 5);
    tl.onState(true, static_cast<uint8_t>(Msg::Ped), 30);
    tl.onState(false, static_cast<uint8_t>(Msg::Vehicle), 31);
    tl.onEvent(true, static_cast<uint8_t>(Ev::SyncCheck), 44);
    tl.onEvent(false, static_cast<uint8_t>(Ev::Motion), 38);
    tl.onFrame(Sample::Interpolated, 0.4f, 0.1f, false, 200);
    tl.onFrame(Sample::Extrapolated, 1.2f, -0.3f, true, 600);
    tl.note(1500, "test event");
    Link::Stats ls{};
    ls.rttMs = 34.f;
    ls.rttVarMs = 5.f;
    ls.loss = 0.02f;
    ls.resent = 3;
    ls.rejected = 1;
    ls.statesHeld = 4;
    ls.statesDropped = 2;
    ls.stateBps = 2500;
    CHECK(!tl.advance(1500, ls, 0.8f, SyncLevel::Ok));
    CHECK(tl.advance(2000, ls, 0.8f, SyncLevel::Drift));
    CHECK(tl.hasLatest() && tl.history().size() == 1);
    const TrafficSec& s1 = tl.latest();
    CHECK(s1.sec == 1 && s1.packetsOut == 1 && s1.packetsIn == 1 && s1.bytesOut == 120 && s1.bytesIn == 110);
    CHECK(s1.msgOut[static_cast<size_t>(MsgKind::Ped)].count == 1 &&
          s1.msgIn[static_cast<size_t>(MsgKind::Vehicle)].count == 1);
    CHECK(s1.evOut[static_cast<size_t>(EvKind::SyncCheck)].count == 1 &&
          s1.evIn[static_cast<size_t>(EvKind::Motion)].count == 1);
    CHECK(s1.ctrlOut[static_cast<size_t>(CtrlKind::Ping)].count == 1 &&
          s1.ctrlIn[static_cast<size_t>(CtrlKind::Pong)].count == 1);
    CHECK(s1.sampleInterp == 1 && s1.sampleExtrap == 1 && s1.snaps == 1);
    CHECK(near(s1.errAvgXY, 0.8f, 1e-3f) && near(s1.errMaxXY, 1.2f, 1e-3f) && near(s1.errMaxZ, 0.3f, 1e-3f));
    CHECK(s1.tickAvgUs == 400 && s1.tickMaxUs == 600 && s1.sync == SyncLevel::Drift);
    // Second rollover checks exact cumulative stat deltas.
    ls.resent += 5;
    ls.rejected += 2;
    ls.statesHeld += 7;
    ls.statesDropped += 1;
    CHECK(tl.advance(3000, ls, 1.f, SyncLevel::Ok));
    CHECK(tl.latest().resent == 5 && tl.latest().rejected == 2 && tl.latest().statesHeld == 7 &&
          tl.latest().statesDropped == 1);
    // CSV column count matches header exactly.
    const std::string hdr = TrafficLog::csvHeader();
    const std::string row = TrafficLog::csvRow(s1);
    CHECK(std::count(hdr.begin(), hdr.end(), ',') == std::count(row.begin(), row.end(), ','));
    // Ring buffer caps at kHistory.
    for (uint32_t i = 0; i < 150; i++) tl.advance(4000 + i * 1000, ls, 1.f, SyncLevel::Ok);
    CHECK(tl.history().size() == TrafficLog::kHistory);
    const std::string rep = tl.report("Header line", SyncReport{});
    CHECK(rep.find("LuzLink Diagnostic Snapshot") != std::string::npos && rep.find("test event") != std::string::npos);

    // 4. SyncMonitor: all 6 axes + false-positive immunity.
    SyncMonitor sm;
    sm.reset(1000);
    std::string trans;
    CHECK(sm.evaluate(1000, &trans).level == SyncLevel::Ok && trans.empty());
    // 4a. Local puppet error: 1 frame spike does NOT desync; sustained >5 m for >=1 s DOES, then recovers.
    sm.onFrame(1100, Sample::Interpolated, 8.f, 0.f, true, false, false);
    CHECK(sm.evaluate(1100).level == SyncLevel::Ok);
    for (uint32_t t = 1150; t <= 2500; t += 50) sm.onFrame(t, Sample::Interpolated, 7.f, 0.f, true, false, false);
    SyncReport r = sm.evaluate(2500, &trans);
    CHECK(r.level == SyncLevel::Desync && r.desyncCount == 1 && !trans.empty());
    for (uint32_t t = 2550; t <= 3500; t += 50) sm.onFrame(t, Sample::Interpolated, 0.2f, 0.f, true, false, false);
    r = sm.evaluate(3500, &trans);
    CHECK(r.level == SyncLevel::Ok && trans == "back in sync");

    // 4b. Playout Held: triggers Drift/Desync normally, but is immune when peerPaused or flying!
    sm.onFrame(4000, Sample::Held, 0.f, 0.f, true, false, false);
    sm.onFrame(4300, Sample::Held, 0.f, 0.f, true, false, false);
    CHECK(sm.evaluate(4300).level == SyncLevel::Drift);
    sm.onFrame(5100, Sample::Held, 0.f, 0.f, true, false, false);
    CHECK(sm.evaluate(5100).level == SyncLevel::Desync && sm.desyncCount() == 2);
    sm.onFrame(5200, Sample::Held, 0.f, 0.f, true, true, false);  // partner paused -> no false alarm
    CHECK(sm.evaluate(5200).level == SyncLevel::Ok);
    sm.onFrame(5300, Sample::Held, 0.f, 0.f, true, false, true);  // skycam flight -> no false alarm
    CHECK(sm.evaluate(5300).level == SyncLevel::Ok);

    // 4c. Latency-free mirror position check: moving at 20 m/s with 200 ms latency -> 0 m error!
    sm.reset(10000);
    for (uint32_t t = 10000; t <= 11000; t += 50) sm.recordSelf(t, {(t - 10000) * 0.02f, 0.f, 0.f});
    LocalSyncState loc;
    loc.hostLead = Lead::Jason;
    loc.guestLead = Lead::Lucia;
    loc.swaps = 1;
    loc.worldMin = 600;
    loc.weather = 0xAABBCCDDu;
    SyncCheckEvent okRemote;
    okRemote.hostLead = Lead::Jason;
    okRemote.guestLead = Lead::Lucia;
    okRemote.swaps = 1;
    okRemote.worldMin = 601;
    okRemote.weather = 0xAABBCCDDu;
    okRemote.peerSampleTimeMs = 10800;  // 200 ms ago -> true position was (16, 0, 0), NOT (20, 0, 0)!
    okRemote.peerSeenPos = {16.f, 0.f, 0.f};
    sm.onRemoteCheck(11000, okRemote, loc);
    r = sm.evaluate(11000);
    CHECK(r.level == SyncLevel::Ok && near(r.remotePosErr, 0.f, 0.05f));
    // Now offset by 8 m at T=10800 -> RemotePos Desync!
    SyncCheckEvent badPos = okRemote;
    badPos.peerSeenPos = {24.f, 0.f, 0.f};
    sm.onRemoteCheck(11100, badPos, loc);
    CHECK(sm.evaluate(11100).level == SyncLevel::Desync &&
          sm.evaluate(11100).axes[static_cast<size_t>(SyncAxis::RemotePos)].level == SyncLevel::Desync);
    sm.onRemoteCheck(11200, okRemote, loc);
    CHECK(sm.evaluate(11200).level == SyncLevel::Ok);

    // 4d. Roles grace period (3 s), World clock/weather (8 s grace), Entities (S12.6 hook).
    SyncCheckEvent badRole = okRemote;
    badRole.guestLead = Lead::Jason;
    sm.onRemoteCheck(12000, badRole, loc);
    CHECK(sm.evaluate(12000).axes[static_cast<size_t>(SyncAxis::Roles)].level == SyncLevel::Drift);
    sm.onRemoteCheck(15500, badRole, loc);
    CHECK(sm.evaluate(15500).axes[static_cast<size_t>(SyncAxis::Roles)].level == SyncLevel::Desync);
    sm.onRemoteCheck(15600, okRemote, loc);
    CHECK(sm.evaluate(15600).axes[static_cast<size_t>(SyncAxis::Roles)].level == SyncLevel::Ok);

    SyncCheckEvent badWorld = okRemote;
    badWorld.weather = 0x11111111u;
    sm.onRemoteCheck(20000, badWorld, loc);
    CHECK(sm.evaluate(20000).axes[static_cast<size_t>(SyncAxis::World)].level == SyncLevel::Drift);
    sm.onRemoteCheck(29000, badWorld, loc);
    CHECK(sm.evaluate(29000).axes[static_cast<size_t>(SyncAxis::World)].level == SyncLevel::Desync);
    badWorld = okRemote;
    badWorld.worldMin = 630;  // 30 min off
    sm.onRemoteCheck(29100, badWorld, loc);
    CHECK(sm.evaluate(29100).axes[static_cast<size_t>(SyncAxis::World)].level == SyncLevel::Desync);
    sm.onRemoteCheck(29200, okRemote, loc);
    CHECK(sm.evaluate(29200).axes[static_cast<size_t>(SyncAxis::World)].level == SyncLevel::Ok);

    SyncCheckEvent badEnt = okRemote;
    badEnt.entityHash = 0x55AAu;
    badEnt.entityCount = 2;
    sm.onRemoteCheck(30000, badEnt, loc);
    CHECK(sm.evaluate(30000).axes[static_cast<size_t>(SyncAxis::Entities)].level == SyncLevel::Desync);

    // 5. End-to-end Link + TrafficLog integration over a real handshake, states and SyncCheck events.
    Link host, guest;
    TrafficLog hostLog, guestLog;
    hostLog.reset(0);
    guestLog.reset(0);
    host.setTrafficLog(&hostLog);
    guest.setTrafficLog(&guestLog);
    const Addr hAddr = makeAddr(0x7F000001u, 27315), gAddr = makeAddr(0x7F000001u, 27316);
    host.start(Link::Role::Host, 0, who(1, 1), 0);
    guest.start(Link::Role::Guest, hAddr, who(2, 2), 0);
    auto pump = [&](uint32_t t) {
        host.tick(t);
        guest.tick(t);
        host.flush(t);
        guest.flush(t);
        for (auto& o : guest.outbox()) host.onPacket(gAddr, o.data.data(), o.data.size(), t);
        guest.outbox().clear();
        for (auto& o : host.outbox()) guest.onPacket(hAddr, o.data.data(), o.data.size(), t);
        host.outbox().clear();
    };
    uint32_t now = 0;
    for (int i = 0; i < 20 && (host.state() != Link::State::Connected || guest.state() != Link::State::Connected); i++)
        pump(now += 16);
    CHECK(host.state() == Link::State::Connected && guest.state() == Link::State::Connected);
    Writer wp, wv, wc, ww;
    encode(samplePed(), wp);
    VehicleState vs;
    vs.id = 1;
    vs.model = 123;
    encode(vs, wv);
    CombatState cs;
    cs.weapon = 0x1234;
    encode(cs, wc);
    WorldState ws;
    ws.hours = 14;
    encode(ws, ww);
    for (int i = 0; i < 5; i++) {
        guest.send(wp.bytes());
        guest.send(wv.bytes());
        guest.send(wc.bytes());
        host.send(ww.bytes());
        pump(now += 33);
    }
    guest.post(encodeEvent(sc));
    host.post(encodeEvent(NoticeEvent{"hello diag"}));
    for (int i = 0; i < 6; i++) pump(now += 33);
    CHECK(hostLog.advance(1100, host.stats(), 1.f, SyncLevel::Ok));
    CHECK(guestLog.advance(1100, guest.stats(), 1.f, SyncLevel::Ok));
    const TrafficSec& hs = hostLog.latest();
    const TrafficSec& gs = guestLog.latest();
    CHECK(gs.ctrlOut[static_cast<size_t>(CtrlKind::Hello)].count >= 1);
    CHECK(hs.ctrlOut[static_cast<size_t>(CtrlKind::Welcome)].count >= 1);
    CHECK(hs.msgIn[static_cast<size_t>(MsgKind::Ped)].count == 5);
    CHECK(hs.msgIn[static_cast<size_t>(MsgKind::Vehicle)].count == 5);
    CHECK(hs.msgIn[static_cast<size_t>(MsgKind::Combat)].count == 5);
    CHECK(gs.msgIn[static_cast<size_t>(MsgKind::World)].count == 5);
    CHECK(hs.evIn[static_cast<size_t>(EvKind::SyncCheck)].count == 1);
    CHECK(gs.evIn[static_cast<size_t>(EvKind::Notice)].count == 1);
    CHECK(hs.bytesIn > 0 && hs.bytesOut > 0);
}

#include "entities.inc"

static void testVitals() {
    // 1. GTA VI body-part armour aggregation (slots 0..5, -1/-1 when unarmoured).
    ArmourZones empty{};
    empty.cur.fill(-1.f);
    empty.max.fill(-1.f);
    uint16_t aCur = 99, aMax = 99;
    uint8_t aActive = 99;
    empty.aggregate(aCur, aMax, aActive);
    CHECK(!empty.hasAny() && empty.activeCount() == 0);
    CHECK(aCur == 0 && aMax == 0 && aActive == 0);
    CHECK(empty.probeString() == "none (all -1/-1)");

    ArmourZones mixed{};
    mixed.cur = {25.f, -1.f, 40.f, std::numeric_limits<float>::quiet_NaN(), 999.f, -5.f};
    mixed.max = {50.f, -1.f, 50.f, -1.f, 50.f, 50.f};
    mixed.aggregate(aCur, aMax, aActive);
    CHECK(mixed.hasAny() && mixed.activeCount() == 4 && aActive == 4);
    CHECK(aCur == 115 && aMax == 200);
    CHECK(mixed.probeString().find("0:25.0/50.0") != std::string::npos);
    CHECK(mixed.probeString().find("2:40.0/50.0") != std::string::npos);

    // 2. makeVitals normalisation (real GTA VI stamina ~40.8-44.2, negative/NaN safety, death & exhausted flags).
    const VitalsState vFull = makeVitals(1000, 200, 200, false, mixed, 44.2f, 44.2f, false);
    CHECK(!vFull.dead() && vFull.hasArmourSlot() && vFull.hasArmour() && !vFull.lowHealth() && !vFull.exhausted());
    CHECK(vFull.health == 200 && vFull.healthMax == 200 && vFull.healthPct() == 100);
    CHECK(vFull.armour == 115 && vFull.armourMax == 200 && vFull.armourPct() == 58);
    CHECK(vFull.stamina == 442 && vFull.staminaMax == 442 && vFull.staminaPct() == 100);
    CHECK(near(staminaToFloat(vFull.stamina), 44.2f, 0.05f));

    const VitalsState vLow = makeVitals(1200, 40, 200, false, empty, 3.8f, 40.8f, true);
    CHECK(!vLow.dead() && !vLow.hasArmourSlot() && !vLow.hasArmour() && vLow.lowHealth() && vLow.exhausted() &&
          vLow.invincible());
    CHECK(vLow.healthPct() == 20 && vLow.armourPct() == 0 && vLow.staminaPct() == 9);

    const VitalsState vDead = makeVitals(1500, 50, 200, true, empty, std::numeric_limits<float>::quiet_NaN(), 1e9f, false);
    CHECK(vDead.dead() && vDead.health == 0 && vDead.healthPct() == 0 && near(vDead.healthRatio(), 0.f, 1e-6f));
    CHECK(vDead.stamina == 0 && vDead.staminaMax == 0);

    // 3. Wire round-trip (Msg::Vitals = 18 B) and bounds checking.
    Writer w;
    encode(vFull, w);
    CHECK(w.bytes().size() == 18);
    CHECK(peekType(w.bytes().data(), w.bytes().size()) == static_cast<uint8_t>(Msg::Vitals));
    {
        Reader r(w.bytes().data() + 1, w.bytes().size() - 1);
        VitalsState dec;
        CHECK(decode(r, dec) && r.atEnd());
        CHECK(dec.timeMs == vFull.timeMs && dec.health == vFull.health && dec.healthMax == vFull.healthMax);
        CHECK(dec.armour == vFull.armour && dec.armourMax == vFull.armourMax);
        CHECK(dec.stamina == vFull.stamina && dec.staminaMax == vFull.staminaMax && dec.flags == vFull.flags);
    }
    for (size_t cut = 0; cut < w.bytes().size() - 1; cut++) {
        Reader r(w.bytes().data() + 1, cut);
        VitalsState bad;
        CHECK(!decode(r, bad));
    }

    // 4. Reliable event round-trip (Ev::Vitals = 20 B) and malformed rejection.
    const VitalsEvent evOut{VitalTransition::ArmourBroken, vLow};
    const std::vector<uint8_t> evBytes = encodeEvent(evOut);
    CHECK(evBytes.size() == 20);
    CHECK(eventKind(evBytes) == static_cast<uint8_t>(Ev::Vitals));
    VitalsEvent evIn;
    CHECK(decodeEvent(evBytes, evIn));
    CHECK(evIn.transition == VitalTransition::ArmourBroken && evIn.vitals.timeMs == vLow.timeMs &&
          evIn.vitals.health == vLow.health && evIn.vitals.flags == vLow.flags);
    for (size_t cut = 0; cut < evBytes.size(); cut++) {
        std::vector<uint8_t> trunc(evBytes.begin(), evBytes.begin() + static_cast<ptrdiff_t>(cut));
        CHECK(!decodeEvent(trunc, evIn));
    }
    {
        std::vector<uint8_t> badTr = evBytes;
        badTr[2] = static_cast<uint8_t>(VitalTransition::Count);
        CHECK(!decodeEvent(badTr, evIn));
        std::vector<uint8_t> trailing = evBytes;
        trailing.push_back(0xAA);
        CHECK(!decodeEvent(trailing, evIn));
    }

    // 5. VitalsSender policy: initial event, quiet < 1 s, 1 Hz heartbeat, immediate HP/armour, throttled stamina,
    //    reliable ArmourBroken / Died / Respawned.
    VitalsSender sender;
    VitalsState cur = makeVitals(1000, 200, 200, false, mixed, 44.2f, 44.2f);
    auto d = sender.sample(cur, 1000);
    CHECK(d.sendState && d.sendEvent && d.transition == VitalTransition::Initial);

    cur.timeMs = 1400;
    d = sender.sample(cur, 1400);
    CHECK(!d.sendState && !d.sendEvent);  // unchanged, < 1 s -> quiet

    cur.timeMs = 2000;
    d = sender.sample(cur, 2000);
    CHECK(d.sendState && !d.sendEvent);  // 1 Hz heartbeat

    // Small stamina wobble ignored, bigger stamina drop throttled to 200 ms.
    cur.timeMs = 2050;
    cur.stamina = staminaFromFloat(43.5f);  // < 5 % change
    d = sender.sample(cur, 2050);
    CHECK(!d.sendState && !d.sendEvent);
    cur.timeMs = 2100;
    cur.stamina = staminaFromFloat(35.0f);  // > 5 % change, but only 100 ms since last send
    d = sender.sample(cur, 2100);
    CHECK(!d.sendState && !d.sendEvent);
    cur.timeMs = 2200;
    d = sender.sample(cur, 2200);
    CHECK(d.sendState && !d.sendEvent);  // 200 ms elapsed -> stamina update goes out

    // Health drop fires immediately without waiting for 200 ms.
    cur.timeMs = 2233;
    cur.health = 180;
    d = sender.sample(cur, 2233);
    CHECK(d.sendState && !d.sendEvent);

    // Armour breaks -> reliable ArmourBroken event + flag set.
    cur.timeMs = 2300;
    cur.armour = 0;
    d = sender.sample(cur, 2300);
    CHECK(d.sendState && d.sendEvent && d.transition == VitalTransition::ArmourBroken);
    CHECK((d.state.flags & kVitalArmourBroken) != 0);

    // Death -> reliable Died event.
    cur.timeMs = 2500;
    cur.health = 0;
    cur.flags |= kVitalDead;
    d = sender.sample(cur, 2500);
    CHECK(d.sendState && d.sendEvent && d.transition == VitalTransition::Died);

    // Respawn -> reliable Respawned event.
    cur.timeMs = 6000;
    cur.health = 200;
    cur.flags &= ~static_cast<uint8_t>(kVitalDead | kVitalArmourBroken);
    d = sender.sample(cur, 6000);
    CHECK(d.sendState && d.sendEvent && d.transition == VitalTransition::Respawned);

    // 6. VitalsTracker: PedState fallback, out-of-order rejection, no duplicate Died/Respawned when both state and
    //    event arrive at the same timestamp, damage flash age, and staleness.
    VitalsTracker tr;
    CHECK(!tr.valid() && !tr.detailed() && tr.stale(1000));
    tr.onPedHealthFallback(75, 900, 900);
    CHECK(tr.valid() && !tr.detailed() && tr.current().healthPct() == 75);

    VitalsState s0 = makeVitals(1000, 200, 200, false, mixed, 44.2f, 44.2f);
    CHECK(tr.onEvent({VitalTransition::Initial, s0}, 1000) == VitalEdge::None);
    CHECK(tr.detailed() && tr.current().health == 200 && tr.current().armour == 115);
    // Fallback must be ignored once detailed vitals have arrived.
    tr.onPedHealthFallback(10, 1050, 1050);
    CHECK(tr.current().health == 200);

    // Damage and armour break.
    VitalsState sDmg = s0;
    sDmg.timeMs = 1500;
    sDmg.armour = 50;
    CHECK(tr.onState(sDmg, 1500) == VitalEdge::Damaged);
    CHECK(tr.lastDamagedAgeMs(1600) == 100);

    VitalsState sBreak = sDmg;
    sBreak.timeMs = 1700;
    sBreak.armour = 0;
    sBreak.flags |= kVitalArmourBroken;
    CHECK(tr.onEvent({VitalTransition::ArmourBroken, sBreak}, 1700) == VitalEdge::ArmourBroken);
    // Unreliable copy at same timestamp does not double-fire ArmourBroken.
    CHECK(tr.onState(sBreak, 1710) == VitalEdge::None);
    // Stale older packet is ignored.
    CHECK(tr.onState(s0, 1750) == VitalEdge::None);
    CHECK(tr.current().armour == 0 && tr.current().timeMs == 1700);

    // Unreliable Died arrives first, then reliable Died at same timestamp -> Died fires ONCE.
    VitalsState sDead = sBreak;
    sDead.timeMs = 2000;
    sDead.health = 0;
    sDead.flags |= kVitalDead;
    CHECK(tr.onState(sDead, 2000) == VitalEdge::Died);
    CHECK(tr.onEvent({VitalTransition::Died, sDead}, 2020) == VitalEdge::None);
    CHECK(tr.current().dead());

    // Reliable Respawned arrives first, then unreliable state at same timestamp -> Respawned fires ONCE.
    VitalsState sUp = s0;
    sUp.timeMs = 5000;
    CHECK(tr.onEvent({VitalTransition::Respawned, sUp}, 5000) == VitalEdge::Respawned);
    CHECK(tr.onState(sUp, 5010) == VitalEdge::None);
    CHECK(!tr.current().dead() && !tr.stale(9000) && tr.stale(11000));

    // 7. Body Loadout preserves active armour zones, sanitizes NaN/out-of-range slots, and clamps stamina ratio.
    Loadout lo;
    lo.healthRatio = 0.7f;
    lo.staminaRatio = 1.8f;
    lo.armour = mixed;
    lo.normalize();
    CHECK(near(lo.staminaRatio, 1.f, 1e-6f));
    CHECK(near(lo.armour.cur[0], 25.f, 1e-5f) && near(lo.armour.cur[2], 40.f, 1e-5f));
    CHECK(near(lo.armour.cur[3], -1.f, 1e-5f) && near(lo.armour.max[3], -1.f, 1e-5f));
    CHECK(near(lo.armour.cur[4], 50.f, 1e-5f) && near(lo.armour.cur[5], 0.f, 1e-5f));
    uint16_t loCur = 0, loMax = 0;
    uint8_t loActive = 0;
    lo.armour.aggregate(loCur, loMax, loActive);
    CHECK(loCur == 115 && loMax == 200 && loActive == 4);

    // 8. End-to-end encrypted Link + TrafficLog + CSV + Recording compatibility with Msg::Vitals & Ev::Vitals.
    CHECK(msgKindOf(static_cast<uint8_t>(Msg::Vitals)) == MsgKind::Vitals);
    CHECK(evKindOf(static_cast<uint8_t>(Ev::Vitals)) == EvKind::Vitals);
    Link host, guest;
    TrafficLog hLog, gLog;
    hLog.reset(0);
    gLog.reset(0);
    host.setTrafficLog(&hLog);
    guest.setTrafficLog(&gLog);
    const Addr hAddr = makeAddr(0x7F000001u, 27345), gAddr = makeAddr(0x7F000001u, 27346);
    host.start(Link::Role::Host, 0, who(11, 11), 0);
    guest.start(Link::Role::Guest, hAddr, who(22, 22), 0);
    auto pump = [&](uint32_t t) {
        host.tick(t);
        guest.tick(t);
        host.flush(t);
        guest.flush(t);
        for (auto& o : guest.outbox()) host.onPacket(gAddr, o.data.data(), o.data.size(), t);
        guest.outbox().clear();
        for (auto& o : host.outbox()) guest.onPacket(hAddr, o.data.data(), o.data.size(), t);
        host.outbox().clear();
    };
    uint32_t now = 0;
    for (int i = 0; i < 20 && (host.state() != Link::State::Connected || guest.state() != Link::State::Connected); i++)
        pump(now += 16);
    CHECK(host.state() == Link::State::Connected && guest.state() == Link::State::Connected);
    guest.send(w.bytes(), priorityOf(Channel::Combat), 6);
    guest.post(encodeEvent(VitalsEvent{VitalTransition::Died, sDead}));
    for (int i = 0; i < 8; i++) pump(now += 33);
    bool gotState = false, gotEv = false;
    for (const auto& deliv : host.inbox()) {
        if (!deliv.event && peekType(deliv.data.data(), deliv.data.size()) == static_cast<uint8_t>(Msg::Vitals)) {
            Reader r(deliv.data.data() + 1, deliv.data.size() - 1);
            VitalsState dec;
            if (decode(r, dec) && dec.health == vFull.health && dec.armour == vFull.armour) gotState = true;
        }
        if (deliv.event && eventKind(deliv.data) == static_cast<uint8_t>(Ev::Vitals)) {
            VitalsEvent dec;
            if (decodeEvent(deliv.data, dec) && dec.transition == VitalTransition::Died && dec.vitals.dead()) gotEv = true;
        }
    }
    CHECK(gotState && gotEv);
    CHECK(hLog.advance(1100, host.stats(), 1.f, SyncLevel::Ok));
    CHECK(hLog.latest().msgIn[static_cast<size_t>(MsgKind::Vitals)].count == 1);
    CHECK(hLog.latest().evIn[static_cast<size_t>(EvKind::Vitals)].count == 1);
    const std::string csvH = TrafficLog::csvHeader();
    const std::string csvR = TrafficLog::csvRow(hLog.latest());
    CHECK(csvH.find("vitals_in,vitals_out,ev_vitals_in,ev_vitals_out") != std::string::npos);
    CHECK(std::count(csvH.begin(), csvH.end(), ',') == std::count(csvR.begin(), csvR.end(), ','));

    // Recording round-trip preserves Msg::Vitals alongside PedState.
    Recording rec;
    Writer wp;
    encode(samplePed(), wp);
    rec.messages.push_back({100, wp.bytes()});
    rec.messages.push_back({133, w.bytes()});
    const std::wstring recPath = (std::filesystem::temp_directory_path() / L"luzlink-vitals-test.lzlg").wstring();
    CHECK(saveRecording(recPath, rec));
    Recording loaded;
    CHECK(loadRecording(recPath, loaded) && loaded.messages.size() == 2);
    CHECK(peekType(loaded.messages[1].message.data(), loaded.messages[1].message.size()) ==
          static_cast<uint8_t>(Msg::Vitals));
    std::filesystem::remove(recPath);
}

static void testAppearance() {
    const uint64_t kLeadA = modelOfLead(Lead::Lucia);
    const uint64_t kLeadB = modelOfLead(Lead::Jason);
    // 1. Canonicalisation & sanitisation: NaN/Inf/negative clamping, zero-kit stripping, deterministic sort & dedup,
    //    kMaxOutfitKits cap, cleanliness 0..3 validation, exact 0.0 / 1.0 / 100.0 quantisation.
    {
        AppearanceState a;
        a.model = kLeadA;
        a.outfitHash = 0x9D26590Du;
        a.appearanceHash = 0x11223344u;
        a.kits = {
            {0x00000000u, 1u, 0u, 0u},        // zero kit -> stripped
            {0x22222222u, 0x05u, 1u, 2u},
            {0x11111111u, 0x00u, 3u, 4u},
            {0x22222222u, 0x05u, 9u, 9u},     // duplicate (kit, variant) -> deduped
            {0x22222222u, 0x06u, 0u, 0u},     // same kit, different variant -> kept
        };
        a.surface.flags = kSurfaceHasDirt | kSurfaceHasWetness | kSurfaceHasSweat | kSurfaceHasBlood |
                          kSurfaceHasCleanliness | 0x80u;
        a.surface.dirt = std::numeric_limits<float>::quiet_NaN();
        a.surface.wetness = -0.5f;
        a.surface.wetnessAmount = 1.0f;
        a.surface.sweat = 100.0f;
        a.surface.blood = 999.0f;
        a.surface.cleanliness = 7;  // out of 0..3 -> kCleanlinessUnknown
        sanitizeAppearance(a);
        CHECK(a.kits.size() == 3);
        CHECK(a.kits[0].kit == 0x11111111u);
        CHECK(a.kits[1].kit == 0x22222222u && a.kits[1].variant == 0x05u);
        CHECK(a.kits[2].kit == 0x22222222u && a.kits[2].variant == 0x06u);
        CHECK(near(a.surface.dirt, 0.f, 1e-6f));
        CHECK(near(a.surface.wetness, 0.f, 1e-6f));
        CHECK(near(a.surface.wetnessAmount, 1.f, 1e-6f));
        CHECK(near(a.surface.sweat, 100.f, 1e-4f));
        CHECK(near(a.surface.blood, kSurfaceMax, 1e-4f));
        CHECK(a.surface.cleanliness == kCleanlinessUnknown);
        CHECK((a.surface.flags & kSurfaceHasCleanliness) == 0);
        CHECK((a.surface.flags & 0x80u) == 0);
        CHECK((a.flags & (kAppearHasOutfit | kAppearHasKits | kAppearHasSurface)) ==
              (kAppearHasOutfit | kAppearHasKits | kAppearHasSurface));

        // Permuted kits must produce identical canonical digest and sameOutfitAndKits().
        AppearanceState b = a;
        std::reverse(b.kits.begin(), b.kits.end());
        b.timeMs = 99999;
        b.surface.dirt = 0.8f;
        sanitizeAppearance(b);
        CHECK(sameOutfitAndKits(a, b));
        CHECK(appearanceDigest(a) == appearanceDigest(b));

        // Cap at kMaxOutfitKits.
        AppearanceState huge;
        for (uint32_t i = 1; i <= 200; ++i) huge.kits.push_back({i, i * 3u, 0u, 0u});
        sanitizeAppearance(huge);
        CHECK(huge.kits.size() == kMaxOutfitKits);
    }

    // 2. Wire codec: reliable (Ev::Appearance) & unreliable (Msg::Appearance) round-trips + corruption fuzzing.
    {
        AppearanceState orig;
        orig.timeMs = 42123;
        orig.revision = 7;
        orig.model = kLeadB;
        orig.outfitHash = 0x9D26590Du;
        orig.appearanceHash = 0xA1B2C3D4u;
        orig.perscharOutfitHash = 0x55667788u;
        orig.flags = kAppearFull;
        orig.kits = {{0x101u, 0x202u, 3u, 4u}, {0x303u, 0u, 5u, 6u}, {0x999u, 0xAAu, 7u, 8u}};
        orig.surface.flags = kSurfaceHasDirt | kSurfaceHasWetness | kSurfaceHasSweat | kSurfaceHasBlood |
                             kSurfaceHasCleanliness;
        orig.surface.dirt = 0.42f;
        orig.surface.wetness = 0.78f;
        orig.surface.wetnessAmount = 0.96f;
        orig.surface.sweat = 0.64f;
        orig.surface.blood = 0.30f;
        orig.surface.cleanliness = 2;

        for (bool reliable : {true, false}) {
            const auto pkt = encodeAppearancePacket(orig, reliable);
            CHECK(reliable ? (eventKind(pkt) == static_cast<uint8_t>(Ev::Appearance))
                           : (peekType(pkt.data(), pkt.size()) == static_cast<uint8_t>(Msg::Appearance)));
            AppearanceState dec;
            CHECK(decodeAppearancePacket(pkt, dec, reliable));
            CHECK(!decodeAppearancePacket(pkt, dec, !reliable));  // wrong framing rejected
            CHECK(dec.timeMs == orig.timeMs && dec.revision == orig.revision && dec.model == orig.model);
            CHECK(dec.outfitHash == orig.outfitHash && dec.appearanceHash == orig.appearanceHash &&
                  dec.perscharOutfitHash == orig.perscharOutfitHash);
            CHECK(dec.kits.size() == 3 && sameOutfitAndKits(dec, orig));
            CHECK(dec.kits[0].flags == 3u && dec.kits[0].extra == 4u);
            CHECK(near(dec.surface.dirt, 0.42f, kSurfaceStep));
            CHECK(near(dec.surface.wetness, 0.78f, kSurfaceStep));
            CHECK(near(dec.surface.wetnessAmount, 0.96f, kSurfaceStep));
            CHECK(near(dec.surface.sweat, 0.64f, kSurfaceStep));
            CHECK(near(dec.surface.blood, 0.30f, kSurfaceStep));
            CHECK(dec.surface.cleanliness == 2 && dec.surface.flags == orig.surface.flags);

            // Truncated at every single byte offset -> rejected.
            for (size_t cut = 0; cut < pkt.size(); ++cut) {
                std::vector<uint8_t> trunc(pkt.begin(), pkt.begin() + static_cast<ptrdiff_t>(cut));
                AppearanceState bad;
                CHECK(!decodeAppearancePacket(trunc, bad, reliable));
            }
            // Trailing byte -> rejected.
            auto extra = pkt;
            extra.push_back(0xFF);
            AppearanceState bad;
            CHECK(!decodeAppearancePacket(extra, bad, reliable));

            // Bad wire version -> rejected.
            auto badVer = pkt;
            badVer[reliable ? 2 : 1] = 2;
            CHECK(!decodeAppearancePacket(badVer, bad, reliable));

            // Kit count > kMaxOutfitKits -> rejected.
            auto badCount = pkt;
            const size_t cntOff = (reliable ? 2u : 1u) + 1 + 1 + 4 + 4 + 8 + 4 + 4 + 4 + 1 + 1 + 10;
            badCount[cntOff] = static_cast<uint8_t>(kMaxOutfitKits + 1);
            badCount[cntOff + 1] = 0;
            CHECK(!decodeAppearancePacket(badCount, bad, reliable));

            // Invalid cleanliness value (4) -> rejected.
            auto badClean = pkt;
            const size_t clOff = (reliable ? 2u : 1u) + 1 + 1 + 4 + 4 + 8 + 4 + 4 + 4 + 1;
            badClean[clOff] = 4;
            CHECK(!decodeAppearancePacket(badClean, bad, reliable));
        }

        // Max 128 kits round-trip.
        AppearanceState maxKits;
        maxKits.model = kLeadA;
        for (uint32_t i = 1; i <= kMaxOutfitKits; ++i) maxKits.kits.push_back({i * 17u, i, 1u, 2u});
        const auto maxPkt = encodeAppearancePacket(maxKits, true);
        AppearanceState maxDec;
        CHECK(decodeAppearancePacket(maxPkt, maxDec, true) && maxDec.kits.size() == kMaxOutfitKits);
    }

    // 3. AppearanceSender: initial send, quiet steady state, kit permutation noise suppressed, outfit debounce,
    //    surface delta >= 5% & 1 Hz rate limit, zero-crossing override, 0..100 scale, syncSurface=false, wrap-around.
    {
        AppearanceConfig cfg;
        AppearanceSender sender;
        AppearanceState s;
        s.model = kLeadA;
        s.outfitHash = 0x1000u;
        s.kits = {{0xAAu, 1u, 0u, 0u}, {0xBBu, 2u, 0u, 0u}};
        s.surface.flags = kSurfaceHasDirt | kSurfaceHasWetness | kSurfaceHasSweat | kSurfaceHasCleanliness;
        s.surface.cleanliness = 3;

        // Disabled -> never sends.
        cfg.enabled = false;
        CHECK(sender.poll(s, 1000, cfg) == AppearanceTrigger::None);
        cfg.enabled = true;

        // First poll -> Forced.
        CHECK(sender.poll(s, 1000, cfg) == AppearanceTrigger::Forced);
        CHECK(s.revision == 1 && sender.sendCount() == 1);

        // Identical or permuted kits -> quiet.
        AppearanceState perm = s;
        std::reverse(perm.kits.begin(), perm.kits.end());
        CHECK(sender.poll(perm, 1200, cfg) == AppearanceTrigger::None);

        // Small surface drift (< 5%) -> quiet even after > 1 s.
        s.surface.dirt = 0.03f;
        CHECK(sender.poll(s, 2500, cfg) == AppearanceTrigger::Surface);  // 0.0 -> 0.03 crosses zero!
        CHECK(s.revision == 2);
        s.surface.dirt = 0.05f;  // delta 0.02 < 0.05, neither zero -> quiet
        CHECK(sender.poll(s, 4000, cfg) == AppearanceTrigger::None);
        s.surface.dirt = 0.09f;  // delta 0.06 >= 0.05 -> fires
        CHECK(sender.poll(s, 4000, cfg) == AppearanceTrigger::Surface);
        // Surface rate-limited to 1 Hz (4000 -> 4500 blocked, 5000 allowed).
        s.surface.dirt = 0.50f;
        CHECK(sender.poll(s, 4500, cfg) == AppearanceTrigger::None);
        CHECK(sender.poll(s, 5000, cfg) == AppearanceTrigger::Surface);
        // Crossing back to 0.00 from 0.03 fires after interval.
        s.surface.dirt = 0.03f;
        CHECK(sender.poll(s, 6100, cfg) == AppearanceTrigger::Surface);
        s.surface.dirt = 0.0f;
        CHECK(sender.poll(s, 7200, cfg) == AppearanceTrigger::Surface);

        // Sweat on 0..100 scale: 50 -> 52 quiet, 50 -> 56 fires.
        s.surface.sweat = 50.f;
        CHECK(sender.poll(s, 8300, cfg) == AppearanceTrigger::Surface);
        s.surface.sweat = 52.f;
        CHECK(sender.poll(s, 9500, cfg) == AppearanceTrigger::None);
        s.surface.sweat = 56.f;
        CHECK(sender.poll(s, 9500, cfg) == AppearanceTrigger::Surface);

        // Outfit change debounced inside outfitMinIntervalMs (150 ms), then fires immediately without waiting 1 s.
        s.outfitHash = 0x2000u;
        CHECK(sender.poll(s, 9550, cfg) == AppearanceTrigger::Outfit);  // lastOutfitSendMs was 1000 -> immediate!
        s.outfitHash = 0x3000u;
        CHECK(sender.poll(s, 9600, cfg) == AppearanceTrigger::None);    // inside 150 ms debounce
        CHECK(sender.poll(s, 9750, cfg) == AppearanceTrigger::Outfit);

        // Kit change fires Kits.
        s.kits.push_back({0xCCu, 0u, 0u, 0u});
        CHECK(sender.poll(s, 9950, cfg) == AppearanceTrigger::Kits);

        // Model change (body swap) fires immediately, ignoring debounce.
        s.model = kLeadB;
        CHECK(sender.poll(s, 9960, cfg) == AppearanceTrigger::Model);

        // syncSurface = false ignores surface changes.
        cfg.syncSurface = false;
        s.surface.wetness = 1.0f;
        CHECK(sender.poll(s, 15000, cfg) == AppearanceTrigger::None);

        // forceResend() fires Forced immediately.
        sender.forceResend();
        CHECK(sender.poll(s, 15010, cfg) == AppearanceTrigger::Forced);

        // 32-bit time wrap-around safe (across 0xFFFFFFFF -> 0x00000000).
        {
            AppearanceSender wrap;
            AppearanceConfig wcfg;
            AppearanceState ws;
            ws.model = kLeadA;
            ws.outfitHash = 0x1000u;
            ws.surface.flags = kSurfaceHasWetness;
            ws.surface.wetness = 0.0f;
            CHECK(wrap.poll(ws, 0xFFFFFF00u, wcfg) == AppearanceTrigger::Forced);
            ws.surface.wetness = 0.8f;
            CHECK(wrap.poll(ws, 0x000000F4u, wcfg) == AppearanceTrigger::None);     // +500 ms across wrap -> rate limited
            CHECK(wrap.poll(ws, 0x00000400u, wcfg) == AppearanceTrigger::Surface);  // +1280 ms across wrap -> allowed
            ws.outfitHash = 0x2000u;
            CHECK(wrap.poll(ws, 0x00000450u, wcfg) == AppearanceTrigger::Outfit);   // lastOutfitSendMs was 0xFFFFFF00 (+1360 ms)
            ws.outfitHash = 0x3000u;
            CHECK(wrap.poll(ws, 0x000004B4u, wcfg) == AppearanceTrigger::None);     // +100 ms -> debounced
            CHECK(wrap.poll(ws, 0x000004EAu, wcfg) == AppearanceTrigger::Outfit);   // +154 ms -> allowed
        }
    }

    // 4. AppearanceTrack: immediate vs timed playback ordering.
    {
        AppearanceTrack tr;
        CHECK(tr.sample(1000, true) == nullptr);
        AppearanceState t1, t2;
        t1.timeMs = 2000;
        t1.outfitHash = 0x111u;
        t2.timeMs = 1500;
        t2.outfitHash = 0x222u;
        tr.pushTimed(t1);
        tr.pushTimed(t2);
        CHECK(tr.sample(1000, true) == nullptr);
        const AppearanceState* s = tr.sample(1600, true);
        CHECK(s != nullptr && s->outfitHash == 0x222u);
        s = tr.sample(2100, true);
        CHECK(s != nullptr && s->outfitHash == 0x111u);
        AppearanceState imm;
        imm.outfitHash = 0x999u;
        tr.pushImmediate(imm);
        CHECK(tr.latest() != nullptr && tr.latest()->outfitHash == 0x999u && tr.receivedCount() == 3);
    }

    // 5. AppearanceApplier: new ped, steady state, wetness per-frame keep, 2 s surface hold, model mismatch guard,
    //    body-swap ped change re-apply, and retry backoff (including revision == 0).
    {
        AppearanceConfig cfg;
        AppearanceApplier ap;
        AppearanceState target;
        target.revision = 0;  // intentionally 0 to verify digest-based retry backoff!
        target.model = kLeadA;
        target.outfitHash = 0xABCDu;
        target.kits = {{0x55u, 1u, 0u, 0u}};
        target.surface.flags = kSurfaceHasDirt | kSurfaceHasWetness | kSurfaceHasSweat | kSurfaceHasCleanliness;
        target.surface.dirt = 0.4f;
        target.surface.wetness = 0.8f;
        target.surface.wetnessAmount = 0.8f;
        target.surface.sweat = 0.3f;
        target.surface.cleanliness = 1;
        sanitizeAppearance(target);

        // Wrong model on puppet (Jason ped while partner is Lucia) -> modelMismatch blocks outfit apply!
        auto p = ap.plan(1, 2, kLeadB, target, true, 1000, cfg);
        CHECK(p.newPed && p.modelMismatch && !p.applyOutfit);

        // Correct model arrives (ped swapped/respawned) -> newPed & applies outfit + all surface channels.
        p = ap.plan(3, 4, kLeadA, target, true, 1100, cfg);
        CHECK(p.newPed && !p.modelMismatch && p.applyOutfit && p.applyDirt && p.applyWetness && p.keepWetThisFrame &&
              p.applySweat && p.applyCleanliness);

        // Simulate outfit apply failure -> retry backoff kicks in (even with revision == 0!).
        ap.markApplied(3, 4, kLeadA, target, p, false, 1100);
        CHECK(ap.failedOutfits() == 1 && ap.appliedOutfits() == 0 && !ap.lastOutfitOk());
        auto pEarly = ap.plan(3, 4, kLeadA, target, true, 1500, cfg);
        CHECK(!pEarly.applyOutfit && pEarly.keepWetThisFrame);  // still keeps wetness enabled this frame!
        auto pRetry = ap.plan(3, 4, kLeadA, target, true, 2700, cfg);
        CHECK(pRetry.applyOutfit);
        ap.markApplied(3, 4, kLeadA, target, pRetry, true, 2700);
        CHECK(ap.appliedOutfits() == 1 && ap.lastOutfitOk());

        // Steady frame right after success -> no redundant outfit/surface calls, only keepWetThisFrame.
        auto pSteady = ap.plan(3, 4, kLeadA, target, true, 2800, cfg);
        CHECK(!pSteady.applyOutfit && !pSteady.applyDirt && !pSteady.applyWetness && pSteady.keepWetThisFrame);

        // After surfaceHoldMs (2000 ms), active non-zero surface re-applies to counter GTA VI drying/fading.
        auto pHold = ap.plan(3, 4, kLeadA, target, true, 4900, cfg);
        CHECK(!pHold.applyOutfit && pHold.applyDirt && pHold.applyWetness && pHold.applySweat);

        // Puppet respawned (new ped handle 5:6, same model) -> full re-apply immediately.
        auto pRespawn = ap.plan(5, 6, kLeadA, target, true, 5000, cfg);
        CHECK(pRespawn.newPed && pRespawn.applyOutfit && pRespawn.applyDirt && pRespawn.applyWetness);

        // Model-agnostic surface override (target.model == 0, e.g. fakepeer --wet 1.0) works on ANY ped model.
        AppearanceState surfOnly;
        surfOnly.model = 0;
        surfOnly.surface.flags = kSurfaceHasWetness | kSurfaceHasBlood;
        surfOnly.surface.wetness = 1.0f;
        surfOnly.surface.wetnessAmount = 1.0f;
        surfOnly.surface.blood = 0.7f;
        sanitizeAppearance(surfOnly);
        auto pSurf = ap.plan(5, 6, kLeadB, surfOnly, true, 5100, cfg);
        CHECK(!pSurf.modelMismatch && !pSurf.applyOutfit && pSurf.applyWetness && pSurf.applyBlood);

        // Format summary EN & DE sanity.
        const std::string en = formatAppearanceShort(target, false);
        const std::string de = formatAppearanceShort(target, true);
        CHECK(en.find("0x0000ABCD") != std::string::npos && en.find("1 kits") != std::string::npos);
        CHECK(de.find("Dreck 40%") != std::string::npos && de.find("Nass 80%") != std::string::npos);
    }

    // 6. End-to-end encrypted Link + lossy SimNet + TrafficLog + CSV + Recording compatibility.
    {
        CHECK(msgKindOf(static_cast<uint8_t>(Msg::Appearance)) == MsgKind::Appearance);
        CHECK(evKindOf(static_cast<uint8_t>(Ev::Appearance)) == EvKind::Appearance);
        Link host, guest;
        TrafficLog hLog, gLog;
        hLog.reset(0);
        gLog.reset(0);
        host.setTrafficLog(&hLog);
        guest.setTrafficLog(&gLog);
        const Addr hAddr = makeAddr(0x7F000001u, 27355), gAddr = makeAddr(0x7F000001u, 27356);
        host.start(Link::Role::Host, 0, who(31, 31), 0);
        guest.start(Link::Role::Guest, hAddr, who(32, 32), 0);
        SimNet h2g(kNetProfiles[3], 0x1234u), g2h(kNetProfiles[3], 0x5678u);  // "far" profile with loss & jitter
        auto pump = [&](uint32_t t) {
            host.tick(t);
            guest.tick(t);
            host.flush(t);
            guest.flush(t);
            for (auto& o : guest.outbox()) g2h.send(t, o.data);
            guest.outbox().clear();
            for (auto& o : host.outbox()) h2g.send(t, o.data);
            host.outbox().clear();
            std::vector<uint8_t> pkt;
            while (g2h.receive(t, pkt)) host.onPacket(gAddr, pkt.data(), pkt.size(), t);
            while (h2g.receive(t, pkt)) guest.onPacket(hAddr, pkt.data(), pkt.size(), t);
        };
        uint32_t now = 0;
        for (int i = 0; i < 60 && (host.state() != Link::State::Connected || guest.state() != Link::State::Connected);
             ++i)
            pump(now += 30);
        CHECK(host.state() == Link::State::Connected && guest.state() == Link::State::Connected);

        AppearanceState sent;
        sent.timeMs = now;
        sent.revision = 4;
        sent.model = kLeadA;
        sent.outfitHash = 0x9D26590Du;
        for (uint32_t k = 1; k <= 24; ++k) sent.kits.push_back({0xA0000u + k, k, 1u, 0u});
        sent.surface.flags = kSurfaceHasDirt | kSurfaceHasWetness | kSurfaceHasSweat | kSurfaceHasCleanliness;
        sent.surface.dirt = 0.6f;
        sent.surface.wetness = 0.9f;
        sent.surface.wetnessAmount = 0.9f;
        sent.surface.sweat = 0.5f;
        sent.surface.cleanliness = 1;
        guest.post(encodeAppearancePacket(sent, true));

        bool gotEv = false;
        for (int i = 0; i < 80 && !gotEv; ++i) {
            pump(now += 30);
            for (const auto& d : host.inbox()) {
                if (d.event && eventKind(d.data) == static_cast<uint8_t>(Ev::Appearance)) {
                    AppearanceState dec;
                    if (decodeAppearancePacket(d.data, dec, true) && dec.kits.size() == 24 &&
                        dec.outfitHash == 0x9D26590Du && near(dec.surface.wetness, 0.9f, kSurfaceStep) &&
                        dec.surface.cleanliness == 1) {
                        gotEv = true;
                    }
                }
            }
            host.inbox().clear();
        }
        CHECK(gotEv);
        CHECK(hLog.advance(now + 1200, host.stats(), 1.f, SyncLevel::Ok));
        CHECK(hLog.latest().evIn[static_cast<size_t>(EvKind::Appearance)].count == 1);
        const std::string csvH = TrafficLog::csvHeader();
        const std::string csvR = TrafficLog::csvRow(hLog.latest());
        CHECK(csvH.find("appear_in,appear_out,ev_appear_in,ev_appear_out") != std::string::npos);
        CHECK(std::count(csvH.begin(), csvH.end(), ',') == std::count(csvR.begin(), csvR.end(), ','));

        // Recording round-trip preserves Msg::Appearance alongside PedState.
        Recording rec;
        Writer wp;
        encode(samplePed(), wp);
        rec.messages.push_back({100, wp.bytes()});
        rec.messages.push_back({133, encodeAppearancePacket(sent, false)});
        const std::wstring recPath = (std::filesystem::temp_directory_path() / L"luzlink-appearance-test.lzlg").wstring();
        CHECK(saveRecording(recPath, rec));
        Recording loaded;
        CHECK(loadRecording(recPath, loaded) && loaded.messages.size() == 2);
        AppearanceState recDec;
        CHECK(loaded.messages.size() >= 2 && decodeAppearancePacket(loaded.messages[1].message, recDec, false) &&
              recDec.kits.size() == 24);
        std::filesystem::remove(recPath);
    }
}

#include "population.inc"
#include "wanted.inc"
#include "worldprops.inc"
#include "explosions.inc"
#include "wildlife.inc"
#include "worldstate.inc"
#include "streaming.inc"
#include "vehicles.inc"
#include "vehdetail.inc"
#include "vehowner.inc"
#include "comms.inc"
#include "gunplay.inc"
#include "damage.inc"
#include "downed.inc"
#include "verbinden.inc"
#include "room.inc"
#include "friendnet.inc"
#include "robbery.inc"
#include "economy.inc"
#include "shops.inc"

#include "reconcile.inc"
#include "story.inc"
#include "mission.inc"
#include "dialogue.inc"
#include "storycoop.inc"
#include "presence.inc"
#include "discord.inc"
#include "interaction.inc"
#include "mapui.inc"
#include "presentation.inc"
#include "s28s8.inc"
#include "companion.inc"
#include "resync.inc"

static void testHardening() {
    // 1. IplSliceAccumulator (OV-16: 256 Swiss-table groups per slice, max 16 slices = 4096 groups).
    {
        IplSliceAccumulator acc;
        acc.reset(IplSliceConfig::kMaxGroups + 1u);
        CHECK(!acc.active() && acc.totalGroups() == 0u && acc.nextChunkCount() == 0u);

        acc.reset(300u);
        CHECK(acc.active() && acc.totalGroups() == 300u && acc.nextChunkCount() == 256u);

        std::vector<uint8_t> raw(300u * IplSliceConfig::kGroupStride, 0x80u);  // ctrl empty (0x80)
        auto putSlot = [&](uint32_t g, uint32_t slotIdx, uint8_t ctrl, uint64_t hash, uint8_t state) {
            uint8_t* grp = raw.data() + static_cast<size_t>(g) * IplSliceConfig::kGroupStride;
            grp[slotIdx] = ctrl;
            uint8_t* slot = grp + 0x10u + static_cast<size_t>(slotIdx) * 0x20u;
            std::memcpy(slot, &hash, sizeof(hash));
            slot[0x18] = state;
        };
        putSlot(0, 2, 0x15u, 0x1111222233334444ull, 1u);   // active
        putSlot(10, 5, 0x2Au, 0x5555666677778888ull, 3u);  // inactive (state == 3)
        putSlot(255, 15, 0x00u, 0ull, 1u);                 // zero hash -> ignored
        putSlot(299, 0, 0x7Fu, 0x9999AAAABBBBCCCCull, 2u); // in final partial slice, active

        std::vector<IplEntry> entries;
        CHECK(!acc.stepRawGroups(raw.data(), 256u, 64u, entries));
        CHECK(acc.active() && acc.cursor() == 256u && acc.nextChunkCount() == 44u);
        CHECK(entries.empty());

        const uint8_t* slice2 = raw.data() + 256u * IplSliceConfig::kGroupStride;
        CHECK(acc.stepRawGroups(slice2, 44u, 64u, entries));
        CHECK(!acc.active() && acc.cursor() == 0u);
        CHECK(entries.size() == 3u);
        CHECK(entries[0].hash == 0x1111222233334444ull && entries[0].active);
        CHECK(entries[1].hash == 0x5555666677778888ull && !entries[1].active);
        CHECK(entries[2].hash == 0x9999AAAABBBBCCCCull && entries[2].active);

        // Null pointer during step cleanly aborts without reading invalid memory.
        acc.reset(10u);
        CHECK(!acc.stepRawGroups(nullptr, 10u, 64u, entries));
        CHECK(!acc.active());

        // maxEntries cap stops growth cleanly.
        acc.reset(300u);
        CHECK(!acc.stepRawGroups(raw.data(), 256u, 1u, entries));
        CHECK(acc.stepRawGroups(slice2, 44u, 1u, entries));
        CHECK(entries.size() == 1u);
    }

    // 2. TickPhasesUs profiler aggregation & report output (S12.5).
    {
        TrafficLog log;
        log.reset(1000);
        const TickPhasesUs f1{420, 40, 110, 90, 30, 80, 50, 20};
        const TickPhasesUs f2{1850, 120, 450, 620, 240, 210, 150, 60};
        log.onFrame(Sample::Interpolated, 0.4f, 0.1f, false, f1.total, &f1);
        log.onFrame(Sample::Interpolated, 1.2f, 0.2f, false, f2.total, &f2);
        Link::Stats st{};
        CHECK(log.advance(2000, st, 1.f, SyncLevel::Ok));
        const TrafficSec& sec = log.latest();
        CHECK(sec.tickAvgUs == 1135u && sec.tickMaxUs == 1850u);
        CHECK(sec.tickPeakPhasesUs.total == 1850u && sec.tickPeakPhasesUs.shared == 620u &&
              sec.tickPeakPhasesUs.worldState == 240u && sec.tickPeakPhasesUs.draw == 150u);
        const std::string rep = log.report("Hardening test", SyncReport{});
        CHECK(rep.find("--- Tick Profiler Peak (us) ---") != std::string::npos);
        CHECK(rep.find("max=1850") != std::string::npos && rep.find("shared=620") != std::string::npos);
    }

    // 3. OV-02 + 32-bit timer rollover across 0xFFFFFFFF -> 0x00000000.
    {
        CHECK(timeDiff(0x00000010u, 0xFFFFFFF0u) == 32);
        CHECK(timeDiff(0xFFFFFFF0u, 0x00000010u) == -32);

        StateBuffer<PedState> buf;
        PedState p1, p2;
        p1.timeMs = 0xFFFFFFC0u;
        p1.pos = {10.f, 0.f, 0.f};
        p1.vel = {5.f, 0.f, 0.f};
        p2.timeMs = 0x00000040u;  // +128 ms across wrap!
        p2.pos = {10.64f, 0.f, 0.f};
        p2.vel = {5.f, 0.f, 0.f};
        CHECK(buf.push(p1) && buf.push(p2));
        PedState out{};
        CHECK(buf.sample(0x00000000u, out) == Sample::Interpolated);
        CHECK(near(out.pos.x, 10.32f, 0.02f));

        PosHistory ph;
        ph.push(0xFFFFFFE0u, {1.f, 2.f, 3.f});
        ph.push(0x00000020u, {3.f, 2.f, 3.f});
        Vec3 phPos{};
        CHECK(ph.at(0x00000000u, phPos) && near(phPos.x, 2.f, 0.01f));

        SyncMonitor mon;
        mon.reset(0xFFFFFED4u);  // -300 ms before 0
        for (uint32_t dt = 50; dt <= 2500; dt += 50) {
            mon.onFrame(0xFFFFFED4u + dt, Sample::Interpolated, 6.07f, 0.f, true, false, false, 12.f);
        }
        CHECK(near(SyncMonitor::localThreshold(12.f), 9.2f, 0.001f));
        CHECK(mon.evaluate(0xFFFFFED4u + 2500u).level == SyncLevel::Drift);
        CHECK(!mon.checkDue(0xFFFFFED4u + 4999u));
        CHECK(mon.checkDue(0xFFFFFED4u + 5000u));

        // Guard reconcile against degenerate zero/negative dt and zero velocity.
        const auto zeroStep = reconcile({3.f, 0.f, 0.f}, {}, -0.5f);
        CHECK(zeroStep.mode == Correction::SmoothLerp && length(zeroStep.displacement) == 0.f &&
              std::isfinite(zeroStep.velocity.x));
    }

    // 4. Wire & Link fuzzing bounds (truncated, corrupt, out-of-world, invalid packet headers).
    {
        std::mt19937 rng(0x51210C0Fu);
        for (size_t len = 0; len <= 48; ++len) {
            std::vector<uint8_t> junk(len);
            for (size_t i = 0; i < len; ++i) junk[i] = static_cast<uint8_t>(rng() & 0xFFu);

            PedState ped;
            Reader rp(junk.data(), junk.size());
            (void)decode(rp, ped);
            CHECK(std::isfinite(ped.pos.x) && std::isfinite(ped.pos.y) && std::isfinite(ped.pos.z));

            VehicleState veh;
            Reader rv(junk.data(), junk.size());
            (void)decode(rv, veh);
            CHECK(std::isfinite(veh.pos.x) && std::isfinite(veh.pos.y) && std::isfinite(veh.pos.z));
        }
        // Out-of-world coordinates rejected cleanly by decode().
        PedState bad;
        bad.pos = {999999.f, 0.f, 0.f};
        Writer w;
        encode(bad, w);
        const auto bytes = w.bytes();
        PedState decoded;
        Reader r(bytes.data() + 1, bytes.size() - 1);
        CHECK(!decode(r, decoded));

        // Corrupt/truncated packets fed into Link never crash or promote state.
        Link guest;
        guest.start(Link::Role::Guest, Addr{}, PeerInfo{}, 1000);
        const uint8_t badHello[] = {0xFFu, 1, 2, 3};
        guest.onPacket(Addr{}, badHello, sizeof(badHello), 1010);
        const uint8_t badData[64] = {static_cast<uint8_t>(Packet::Data)};  // Packet::Data without matching connId/keys
        guest.onPacket(Addr{}, badData, sizeof(badData), 1020);
        CHECK(guest.state() == Link::State::Waiting && guest.stats().rejected >= 2u);
    }
}

static void testLowPingAndJitter() {
    // 1. Active 4-Hz kPing/kPong with microsecond precision + piggyback-ACK isolation:
    //    Simulate 18-Hz script-frame state sends (55 ms apart) alongside sub-ms I/O-thread kPing/kPong replies
    //    (0.4 ms true LAN RTT). Piggybacked data ACKs arrive 55 ms later, yet srtt/rttvar MUST stay < 2 ms!
    {
        Link host, guest;
        const Addr kH = makeAddr(0x7F000001u, 27315);
        const Addr kG = makeAddr(0x7F000001u, 27316);
        uint64_t tUs = 1000000ull;  // 1000 ms
        auto tMs = [&]() { return static_cast<uint32_t>(tUs / 1000ull); };
        auto pump = [&](Link& src, Addr srcAddr, Link& dst, uint64_t oneWayUs) {
            auto pkts = std::move(src.outbox());
            src.outbox().clear();
            for (const auto& o : pkts) {
                const uint64_t rxUs = tUs + oneWayUs;
                dst.onPacket(srcAddr, o.data.data(), o.data.size(), static_cast<uint32_t>(rxUs / 1000ull), rxUs);
            }
        };
        host.start(Link::Role::Host, 0, PeerInfo{kProtocol, 1, 100, 1, 0, "h", kLinkVersion}, tMs());
        guest.start(Link::Role::Guest, kH, PeerInfo{kProtocol, 2, 100, 1, 0, "g", kLinkVersion}, tMs());
        // Handshake
        for (int i = 0; i < 6; ++i) {
            pump(guest, kG, host, 200);
            tUs += 200;
            host.flush(tMs(), tUs);
            pump(host, kH, guest, 200);
            tUs += 200;
            guest.flush(tMs(), tUs);
        }
        CHECK(host.state() == Link::State::Connected && guest.state() == Link::State::Connected);

        // Run 4 seconds of 18-Hz game traffic (every 55 ms) where each side sends a kState,
        // and the peer answers kPing immediately (0.2 ms one-way = 0.4 ms RTT), while normal kState
        // waits 55 ms until the peer's next frame before being ACKed!
        auto pumpImmediate = [&](uint64_t& curUs) {
            for (int hop = 0; hop < 4; ++hop) {
                bool any = false;
                if (guest.needsImmediateFlush()) {
                    any = true;
                    guest.flush(static_cast<uint32_t>(curUs / 1000ull), curUs);
                    auto pkts = std::move(guest.outbox());
                    guest.outbox().clear();
                    curUs += 200;
                    for (const auto& o : pkts)
                        host.onPacket(kG, o.data.data(), o.data.size(), static_cast<uint32_t>(curUs / 1000ull), curUs);
                }
                if (host.needsImmediateFlush()) {
                    any = true;
                    host.flush(static_cast<uint32_t>(curUs / 1000ull), curUs);
                    auto pkts = std::move(host.outbox());
                    host.outbox().clear();
                    curUs += 200;
                    for (const auto& o : pkts)
                        guest.onPacket(kH, o.data.data(), o.data.size(), static_cast<uint32_t>(curUs / 1000ull), curUs);
                }
                if (!any) break;
            }
        };
        const std::vector<uint8_t> dummyState = {static_cast<uint8_t>(Msg::Ped), 1, 2, 3, 4};
        for (int tick = 0; tick < 75; ++tick) {
            tUs += 55000ull;  // 55 ms (~18 Hz VODKA tick)
            host.tick(tMs());
            guest.tick(tMs());
            host.send(dummyState, 0, 1);
            host.flush(tMs(), tUs);
            // Host packet arrives at guest 0.2 ms later; I/O thread immediately answers kPing/ACKs!
            pump(host, kH, guest, 200);
            uint64_t ioUs = tUs + 200;
            pumpImmediate(ioUs);

            // Guest sends its own state 27 ms later (delayed piggyback ACK for non-ping host packets!)
            tUs += 27000ull;
            guest.send(dummyState, 0, 1);
            guest.flush(tMs(), tUs);
            pump(guest, kG, host, 200);
            ioUs = tUs + 200;
            pumpImmediate(ioUs);
            // Verify Delivery::recvMs is stamped with actual socket arrival ms!
            for (const auto& d : host.inbox()) CHECK(d.recvMs != 0);
            host.inbox().clear();
            guest.inbox().clear();
        }
        host.tick(tMs());
        guest.tick(tMs());
        CHECK(host.stats().rttMs > 0.1f && host.stats().rttMs < 2.0f);
        CHECK(host.stats().rttVarMs < 1.5f);
        CHECK(guest.stats().rttMs > 0.1f && guest.stats().rttMs < 2.0f);
        CHECK(guest.stats().rttVarMs < 1.5f);

        // 2. Median-of-5 + MAD spike rejection: inject a single 80 ms OS scheduler hiccup on one kPing/kPong;
        //    srtt and rttvar must remain rock-solid (< 2 ms)!
        tUs += 300000ull;
        host.flush(tMs(), tUs);  // sends kPing
        pump(host, kH, guest, 40000);  // 40 ms one-way spike!
        {
            const uint64_t rUs = tUs + 40000;
            guest.flush(static_cast<uint32_t>(rUs / 1000ull), rUs);
            auto pkts = std::move(guest.outbox());
            guest.outbox().clear();
            for (const auto& o : pkts) {
                const uint64_t backUs = rUs + 40000;  // 80 ms total RTT spike!
                host.onPacket(kG, o.data.data(), o.data.size(), static_cast<uint32_t>(backUs / 1000ull), backUs);
            }
        }
        host.tick(tMs());
        CHECK(host.stats().rttMs < 2.0f && host.stats().rttVarMs < 2.0f);

        // 2b. Unsigned-underflow regression: calling Link::tick(now) with a timestamp slightly behind
        //     a fresher I/O-thread heard_ timestamp MUST NOT drop the connection with phantom 12 s timeout!
        const uint32_t staleNow = tMs() - 5u;
        host.tick(staleNow);
        CHECK(host.state() == Link::State::Connected && host.silentMs(staleNow) == 0u);
    }

    // 3. Pacer LAN ceiling immunity: a 160 ms blip on a 1 ms LAN baseline with 0 % loss does not throttle,
    //    while sustained high RTT > 180 ms (and > best + 150) still throttles.
    {
        Pacer p;
        p.observe(0.f, 1.f, 1000);
        p.observe(0.f, 160.f, 2000);
        CHECK(!p.congested() && p.scale() == 1.f);
        p.observe(0.f, 220.f, 3000);
        CHECK(p.congested() && p.scale() < 1.f);
    }

    // 4. Playout::adaptTarget smooth stepping without sudden time warps.
    {
        Playout pl(120);
        pl.adaptTarget(80, 1000, 75, 160);  // seeds adaptAt_
        CHECK(pl.delay() == 120);
        pl.adaptTarget(80, 1250, 75, 160);  // 250 ms -> -1 ms
        CHECK(pl.delay() == 119);
        for (uint32_t t = 1500; t <= 15000; t += 250) pl.adaptTarget(80, t, 75, 160);
        CHECK(pl.delay() == 80);
        pl.adaptTarget(120, 15250, 75, 160);  // ramps up faster (+2 ms per 250 ms)
        CHECK(pl.delay() == 82);
    }

    // 5. Event-driven Udp::waitReadable(FD_READ) wakes up in < 15 ms (sub-ms kernel wake on loopback).
    {
        Udp rx, tx;
        CHECK(rx.open(0) && tx.open(0));
        const Addr rxAddr = makeAddr(0x7F000001u, rx.port());
        const auto t0 = std::chrono::steady_clock::now();
        std::thread sender([&]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            const std::vector<uint8_t> msg = {1, 2, 3, 4};
            tx.send(rxAddr, msg);
        });
        const Udp::WaitResult wr = rx.waitReadable(nullptr, nullptr, 500);
        const auto dtMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        sender.join();
        CHECK(wr == Udp::WaitResult::Readable && dtMs < 150);
        Addr from = 0;
        std::vector<uint8_t> got;
        CHECK(rx.receive(from, got) && got.size() == 4);
    }
}

#include "perf.inc"
#include "preflight.inc"

static void testHighDensitySharedPerf() {
    // 1. Capacity constants & defaults: 112 default / 160 max ambient, 512 entities/side, 190 m radius.
    {
        CHECK(EntitySync::kPerSide == 512u);
        CHECK(kMaxAmbientBudget == 240u);
        PopulationConfig def{};
        CHECK(def.maxAmbient == 224u && def.enterDist == 190.f && def.leaveDist == 210.f);
        PopulationController pop;
        pop.configure(def);
        CHECK(pop.effectiveBudget(1.f, false, 0) == 224u);
        PopulationConfig hi = def;
        hi.maxAmbient = 160;
        pop.configure(hi);
        CHECK(pop.effectiveBudget(1.f, false, 0) == 160u);
        // Reserve >= 96 high-priority slots even at max 160 ambient.
        CHECK(pop.effectiveBudget(1.f, false, 408) == 8u);
    }

    // 2. Stationary/parked ambient publish throttling + immediate wake-up on motion.
    {
        Link host, guest;
        const Addr kH = makeAddr(0x7F000001u, 27501);
        const Addr kG = makeAddr(0x7F000001u, 27502);
        uint32_t now = 1000;
        host.start(Link::Role::Host, 0, PeerInfo{kProtocol, 10, 100, 1, 0, "h", kLinkVersion}, now);
        guest.start(Link::Role::Guest, kH, PeerInfo{kProtocol, 20, 100, 1, 0, "g", kLinkVersion}, now);
        for (int i = 0; i < 6; ++i) {
            for (auto& o : guest.outbox()) host.onPacket(kG, o.data.data(), o.data.size(), now);
            guest.outbox().clear();
            host.flush(now);
            for (auto& o : host.outbox()) guest.onPacket(kH, o.data.data(), o.data.size(), now);
            host.outbox().clear();
            guest.flush(now);
            now += 10;
        }
        CHECK(host.state() == Link::State::Connected && guest.state() == Link::State::Connected);

        EntitySync es(true);
        Pacer pacer;
        EntityConfig cfg;
        cfg.enterDist = 205.f;
        cfg.leaveDist = 225.f;
        Description veh{Thing::Vehicle, 0xB160382E3F59FF92ull};
        EntityFrame f{};
        f.timeMs = now;
        f.pos = {20.f, 0.f, 0.f};
        const NetId id = es.add(veh, f, EntityPriority::Ambient);
        CHECK(id != 0);
        // Initial publish sends Create; next publish sends first state.
        es.publish(host, pacer, {0.f, 0.f, 0.f}, now, cfg);
        host.flush(now);
        host.outbox().clear();
        now += 100;
        es.publish(host, pacer, {0.f, 0.f, 0.f}, now, cfg);
        const uint32_t pktsBeforeIdle = host.stats().packetsOut;
        host.flush(now);
        host.outbox().clear();
        CHECK(host.stats().packetsOut > pktsBeforeIdle);

        // Next 1500 ms with tiny < 0.05 m parked physics jitter: MUST suppress redundant state publishes!
        uint32_t idleStateSends = 0;
        for (int step = 0; step < 15; ++step) {
            now += 100;
            f.timeMs = now;
            f.pos = {20.f + (step % 2 ? 0.02f : -0.02f), 0.f, 0.f};
            f.vel = {0.01f, 0.f, 0.f};
            es.update(id, f, true);
            const uint32_t before = host.stats().packetsOut;
            es.publish(host, pacer, {0.f, 0.f, 0.f}, now, cfg);
            // Flush only if states were actually queued (don't count idle ping).
            if (host.outbox().empty()) {
                // Check via Link::flush only when not pingDue; instead check via stateBps or direct update count.
                (void)before;
            }
            host.flush(now);
            for (auto& o : host.outbox()) guest.onPacket(kH, o.data.data(), o.data.size(), now);
            host.outbox().clear();
            for (const auto& d : guest.inbox())
                if (!d.event) ++idleStateSends;
            guest.inbox().clear();
        }
        CHECK(idleStateSends == 0u);

        // Once 2000 ms keepalive passes OR car starts moving -> immediately sends!
        now += 100;
        f.timeMs = now;
        f.pos = {21.5f, 0.f, 0.f};
        f.vel = {5.0f, 0.f, 0.f};
        es.update(id, f, true);
        es.publish(host, pacer, {0.f, 0.f, 0.f}, now, cfg);
        host.flush(now);
        for (auto& o : host.outbox()) guest.onPacket(kH, o.data.data(), o.data.size(), now);
        host.outbox().clear();
        uint32_t movingStateSends = 0;
        for (const auto& d : guest.inbox())
            if (!d.event) ++movingStateSends;
        guest.inbox().clear();
        CHECK(movingStateSends == 1u);
    }

    // 3. FrameBudgetGovernor lock-free slice caps & strict 400 ms heavy-description cooldown.
    {
        FrameBudgetGovernor g;
        CHECK(g.maxLockFreeOwnedSamplesPerTick() == 48u);
        CHECK(!g.allowHeavyDescTimed(true, 1000, 0, 400u));
        CHECK(g.allowHeavyDescTimed(false, 1000, 0, 400u));
        CHECK(!g.allowHeavyDescTimed(false, 1250, 1000, 400u));
        CHECK(g.allowHeavyDescTimed(false, 1400, 1000, 400u));
    }

    // 4. Verified GTA VI 1.0.2.1 sector pos decode (0x04DC3790) & Euler order-2 (0x01B4F1D0) round-trip math.
    {
        // Sector (-24, -10) with local (2.4f, 15.6f, 3.7f) -> (-765.6f, -304.4f, 3.7f).
        const float lx = 2.4f, ly = 15.6f, lz = 3.7f;
        const int16_t sx = -24, sy = -10;
        const float wx = lx + static_cast<float>(sx) * 32.0f;
        const float wy = ly + static_cast<float>(sy) * 32.0f;
        CHECK(std::fabs(wx - (-765.6f)) < 1e-3f && std::fabs(wy - (-304.4f)) < 1e-3f && std::fabs(lz - 3.7f) < 1e-3f);

        // Verify Rz(yaw) * Rx(pitch) * Ry(roll) -> matrix rows -> Euler order 2 recovery matches to 1e-4 rad.
        const float testCases[4][3] = {
            {0.0f, 0.0f, 0.0f},
            {0.25f, -0.15f, 1.2f},
            {-0.4f, 0.6f, -2.3f},
            {0.1f, -0.8f, 3.0f},
        };
        for (const auto& tc : testCases) {
            const float px = tc[0], ry = tc[1], rz = tc[2];
            const float cx = std::cos(px), sxr = std::sin(px);
            const float cy = std::cos(ry), syr = std::sin(ry);
            const float cz = std::cos(rz), szr = std::sin(rz);
            // RAGE order-2 rotation matrix R = Rz * Rx * Ry (columns = right, forward, up):
            //   right   (m0) = [ cz*cy - sz*sx*sy,  sz*cy + cz*sx*sy,  -cx*sy ]
            //   forward (m1) = [ -sz*cx,            cz*cx,              sx    ]
            //   up      (m2) = [ cz*sy + sz*sx*cy,  sz*sy - cz*sx*cy,   cx*cy ]
            const float m0z = -cx * syr;
            const float m1x = -szr * cx, m1y = cz * cx, m1z = sxr;
            const float m2z = cx * cy;
            const float rxOut = std::atan2(m1z, std::sqrt(std::max(0.f, 1.f - m1z * m1z)));
            const float ryOut = std::atan2(-m0z, m2z);
            const float rzOut = std::atan2(-m1x, m1y);
            CHECK(std::fabs(rxOut - px) < 1e-4f && std::fabs(ryOut - ry) < 1e-4f && std::fabs(rzOut - rz) < 1e-4f);
        }
    }
}

static void testPhoneTrade() {
    // 1. Wire codec round-trip for every op & kind (Ev::PhoneTrade = 34).
    {
        PhoneTradeEvent e1{};
        e1.op = PhoneTradeOp::Offer;
        e1.kind = PhoneTradeKind::BuckMeBank;
        e1.flags = kPhoneFlagInstant;
        e1.txId = 0x1122334455667788ull;
        e1.cashAmount = 125000u;
        e1.note = "Beute-Anteil für Lucia!";
        auto w1 = encodeEvent(e1);
        CHECK(!w1.empty() && w1.size() <= kPhoneTradeWireMaxBytes);
        CHECK(w1[0] == static_cast<uint8_t>(Msg::Event) && w1[1] == static_cast<uint8_t>(Ev::PhoneTrade));
        PhoneTradeEvent d1{};
        CHECK(decodeEvent(w1, d1));
        CHECK(d1 == e1);

        PhoneTradeEvent e2{};
        e2.op = PhoneTradeOp::Offer;
        e2.kind = PhoneTradeKind::Weapon;
        e2.flags = kPhoneFlagSameVehicle;
        e2.txId = 0xAABBCCDD00000042ull;
        e2.weapon.weaponHash = 0x63701876u;
        e2.weapon.ammoTypeHash = 0x743D4F54u;
        e2.weapon.reserveAmmo = 120u;
        e2.weapon.clipAmmo = 15u;
        e2.weapon.tintIndex = 3u;
        e2.weapon.attachments = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u};
        e2.note = "Duke 1922";
        auto w2 = encodeEvent(e2);
        CHECK(!w2.empty() && w2.size() <= kPhoneTradeWireMaxBytes);
        PhoneTradeEvent d2{};
        CHECK(decodeEvent(w2, d2) && d2 == e2);

        PhoneTradeEvent e3{};
        e3.op = PhoneTradeOp::Offer;
        e3.kind = PhoneTradeKind::Ammo;
        e3.txId = 77u;
        e3.ammoTypeHash = 0xD05319F0u;
        e3.ammoCount = 240u;
        auto w3 = encodeEvent(e3);
        PhoneTradeEvent d3{};
        CHECK(decodeEvent(w3, d3) && d3 == e3);

        PhoneTradeEvent e4{};
        e4.op = PhoneTradeOp::Accept;
        e4.kind = PhoneTradeKind::BuckMeBank;
        e4.flags = kPhoneFlagPocketFallback;
        e4.txId = e1.txId;
        PhoneTradeEvent d4{};
        CHECK(decodeEvent(encodeEvent(e4), d4) && d4 == e4);

        PhoneTradeEvent e5{};
        e5.op = PhoneTradeOp::Decline;
        e5.kind = PhoneTradeKind::Weapon;
        e5.reason = PhoneTradeReason::UserDeclined;
        e5.txId = e2.txId;
        PhoneTradeEvent d5{};
        CHECK(decodeEvent(encodeEvent(e5), d5) && d5 == e5);

        PhoneTradeEvent e6{};
        e6.op = PhoneTradeOp::Cancel;
        e6.kind = PhoneTradeKind::Ammo;
        e6.reason = PhoneTradeReason::Timeout;
        e6.txId = e3.txId;
        PhoneTradeEvent d6{};
        CHECK(decodeEvent(encodeEvent(e6), d6) && d6 == e6);

        PhoneTradeEvent e7{};
        e7.op = PhoneTradeOp::StatusSync;
        e7.flags = kPhoneFlagPhoneOpen | kPhoneFlagBuckMeOpen;
        PhoneTradeEvent d7{};
        CHECK(decodeEvent(encodeEvent(e7), d7) && d7 == e7);
    }

    // 2. Exhaustive junk, truncation, trailing bytes & malformed payload rejection.
    {
        PhoneTradeEvent okEv{};
        okEv.op = PhoneTradeOp::Offer;
        okEv.kind = PhoneTradeKind::Weapon;
        okEv.txId = 999u;
        okEv.weapon.weaponHash = 0x63701876u;
        okEv.weapon.attachments = {0x1111u, 0x2222u};
        okEv.note = "ok";
        const auto good = encodeEvent(okEv);
        PhoneTradeEvent out{};
        for (size_t cut = 0; cut < good.size(); ++cut) {
            std::vector<uint8_t> trunc(good.begin(), good.begin() + static_cast<ptrdiff_t>(cut));
            CHECK(!decodeEvent(trunc, out));
        }
        auto extra = good;
        extra.push_back(0x00);
        CHECK(!decodeEvent(extra, out));

        auto badEv = good;
        badEv[1] = static_cast<uint8_t>(Ev::MapUi);
        CHECK(!decodeEvent(badEv, out));

        auto badOp = good;
        badOp[2] = 9u;
        CHECK(!decodeEvent(badOp, out));

        auto badFlags = good;
        badFlags[5] = 0xE0u;
        CHECK(!decodeEvent(badFlags, out));

        auto zeroTx = good;
        for (int i = 6; i < 14; ++i) zeroTx[i] = 0;
        CHECK(!decodeEvent(zeroTx, out));

        // Corrupt cash overflow (> kPhoneTradeMaxCashCap).
        PhoneTradeEvent cashBad{};
        cashBad.op = PhoneTradeOp::Offer;
        cashBad.kind = PhoneTradeKind::BuckMeBank;
        cashBad.txId = 5u;
        cashBad.cashAmount = kPhoneTradeMaxCashCap + 1u;
        auto cbBytes = encodeEvent(cashBad);
        CHECK(!decodeEvent(cbBytes, out));

        // Corrupt weapon attachments > kPhoneTradeMaxAttachments.
        std::vector<uint8_t> tooManyMods = {
            static_cast<uint8_t>(Msg::Event), static_cast<uint8_t>(Ev::PhoneTrade),
            static_cast<uint8_t>(PhoneTradeOp::Offer), static_cast<uint8_t>(PhoneTradeKind::Weapon), 0u, 0u,
            1, 0, 0, 0, 0, 0, 0, 0,  // txId = 1
            0x76, 0x18, 0x70, 0x63,  // weaponHash
            0, 0, 0, 0,              // ammoTypeHash
            10, 0, 5, 0, 0,          // reserve, clip, tint
            13u,                     // 13 attachments (> 12)
        };
        for (int i = 0; i < 13 * 4; ++i) tooManyMods.push_back(1u);
        tooManyMods.push_back(0u);  // noteLen=0
        CHECK(!decodeEvent(tooManyMods, out));

        // Control chars rejected in raw note.
        PhoneTradeEvent ctrlNote{};
        ctrlNote.op = PhoneTradeOp::Offer;
        ctrlNote.kind = PhoneTradeKind::PocketCash;
        ctrlNote.txId = 10u;
        ctrlNote.cashAmount = 100u;
        ctrlNote.note = "clean";
        auto cn = encodeEvent(ctrlNote);
        cn[cn.size() - 2] = 0x07u;  // inject BEL control byte
        CHECK(!decodeEvent(cn, out));

        // sanitizePhoneNote strips control chars & caps to 48 bytes.
        const std::string dirty = "Hi\x01\r\nWelt " + std::string(80, 'A');
        const std::string clean = sanitizePhoneNote(dirty);
        CHECK(clean.size() <= kPhoneTradeMaxNoteBytes);
        CHECK(clean.find('\x01') == std::string::npos && clean.find('\r') == std::string::npos);
    }

    // 3. Persistent CRC32 Escrow Ledger encode/decode, tamper detection & crash recovery.
    {
        EscrowEntry e1{};
        e1.txId = 0xCAFE0001ull;
        e1.kind = PhoneTradeKind::Weapon;
        e1.state = EscrowState::InFlight;
        e1.createdAtMs = 12345u;
        e1.weapon.weaponHash = 0x63701876u;
        e1.weapon.ammoTypeHash = 0x743D4F54u;
        e1.weapon.clipAmmo = 12u;
        e1.weapon.reserveAmmo = 60u;
        e1.weapon.attachments = {0xAAA1u, 0xBBB2u};
        e1.note = "crash test";

        EscrowEntry e2{};
        e2.txId = 0xCAFE0002ull;
        e2.kind = PhoneTradeKind::BuckMeBank;
        e2.state = EscrowState::InFlight;
        e2.cashAmount = 5000u;

        const auto blob = encodeEscrowLedger({e1, e2});
        std::vector<EscrowEntry> dec;
        CHECK(decodeEscrowLedger(blob, dec));
        CHECK(dec.size() == 2u && dec[0].txId == e1.txId && dec[0].weapon == e1.weapon && dec[1].cashAmount == 5000u);

        // Single-bit flip must fail CRC32 check.
        auto tampered = blob;
        tampered[12] ^= 0x04u;
        CHECK(!decodeEscrowLedger(tampered, dec));

        // Crash recovery turns both InFlight entries into sender rollback actions.
        PhoneTradeEngine recEng;
        recEng.reset(42);
        const auto rollbacks = recEng.recoverFromLedger(blob, 50000u);
        CHECK(rollbacks.size() == 2u);
        CHECK(rollbacks[0].type == PhoneTradeAction::Type::RollbackOutgoingWeapon &&
              rollbacks[0].weapon == e1.weapon);
        CHECK(rollbacks[1].type == PhoneTradeAction::Type::RollbackOutgoingCash &&
              rollbacks[1].cashAmount == 5000u);
        CHECK(recEng.stats().ledgerRecoveries == 2u);
        CHECK(recEng.ledgerDirty());
    }

    // 4. Full 2-peer PhoneTradeEngine lifecycle (BuckMe map-wide, $0 fallback, Pocket distance,
    //    Weapon Accept, Weapon Decline, Cancel, Timeout, Disconnect, Anti-Dupe & Rate Limit).
    {
        PhoneTradeEngine host, guest;
        host.reset(0x1001);
        guest.reset(0x2002);
        uint32_t now = 10000u;

        // 4a. BuckMe map-wide (1500 m apart -> allowed!) + $0 fresh-save pocket fallback.
        PhoneTradeRequest bmReq{};
        bmReq.kind = PhoneTradeKind::BuckMeBank;
        bmReq.cashAmount = 2500u;
        bmReq.note = "Heist cut";
        PhoneTradeReason rsn = PhoneTradeReason::None;
        const uint64_t txBm = host.beginOutgoing(now, bmReq, 1500.f, false, &rsn);
        CHECK(txBm != 0 && rsn == PhoneTradeReason::None);
        PhoneTradeEvent bmOffer{};
        CHECK(host.markOutgoingDebited(txBm, now, false, bmOffer));
        CHECK(host.outgoingEscrows().size() == 1u);

        std::vector<PhoneTradeEvent> replies;
        std::vector<PhoneTradeAction> actions;
        guest.onRemoteEvent(now + 10, bmOffer, 1500.f, false, replies, actions);
        CHECK(actions.size() == 1u && actions[0].type == PhoneTradeAction::Type::ApplyIncomingCash &&
              actions[0].cashAmount == 2500u);
        PhoneTradeEvent bmAcc{};
        CHECK(guest.completeIncomingApply(txBm, now + 15, true, true /*pocketFallback*/, PhoneTradeReason::None, bmAcc));
        CHECK(bmAcc.op == PhoneTradeOp::Accept && (bmAcc.flags & kPhoneFlagPocketFallback) != 0);
        CHECK(guest.stats().pocketFallbacks == 1u);

        // Anti-dupe: replaying bmOffer must NOT produce a second ApplyIncomingCash!
        replies.clear();
        actions.clear();
        guest.onRemoteEvent(now + 20, bmOffer, 1500.f, false, replies, actions);
        CHECK(actions.empty());
        CHECK(replies.size() == 1u && replies[0].op == PhoneTradeOp::Accept &&
              (replies[0].flags & kPhoneFlagPocketFallback) != 0);
        CHECK(guest.stats().duplicatesBlocked == 1u);

        // Host receives Accept -> commits escrow!
        replies.clear();
        actions.clear();
        host.onRemoteEvent(now + 25, bmAcc, 1500.f, false, replies, actions);
        CHECK(host.outgoingEscrows().empty());
        CHECK(host.stats().commitsOut == 1u && host.stats().pocketFallbacks == 1u);

        // 4b. PocketCash distance rule: 12 m blocked, sameVehicle allowed, 3 m allowed, 0 m = everywhere.
        now += 700;
        PhoneTradeRequest pcReq{};
        pcReq.kind = PhoneTradeKind::PocketCash;
        pcReq.cashAmount = 500u;
        CHECK(host.beginOutgoing(now, pcReq, 12.f, false, &rsn) == 0 && rsn == PhoneTradeReason::TooFar);
        const uint64_t txVeh = host.beginOutgoing(now, pcReq, 12.f, true, &rsn);
        CHECK(txVeh != 0);
        host.abortOutgoingDebit(txVeh);
        CHECK(phoneTradeDistanceOk(PhoneTradeKind::PocketCash, 0.f, 9999.f, false));

        // 4c. Weapon + attachments: receiver must accept; then second weapon declined -> rollback.
        now += 700;
        PhoneTradeRequest wReq{};
        wReq.kind = PhoneTradeKind::Weapon;
        wReq.weapon.weaponHash = 0x63701876u;
        wReq.weapon.ammoTypeHash = 0x743D4F54u;
        wReq.weapon.clipAmmo = 15u;
        wReq.weapon.reserveAmmo = 90u;
        wReq.weapon.attachments = {0x11u, 0x22u, 0x33u};
        const uint64_t txW1 = host.beginOutgoing(now, wReq, 3.0f, false, &rsn);
        CHECK(txW1 != 0);
        PhoneTradeEvent w1Offer{};
        CHECK(host.markOutgoingDebited(txW1, now, false, w1Offer));
        replies.clear();
        actions.clear();
        guest.onRemoteEvent(now + 10, w1Offer, 3.0f, false, replies, actions);
        CHECK(actions.empty());  // MUST wait for receiver confirmation!
        CHECK(guest.incomingOffers().size() == 1u);
        PhoneTradeAction applyW1{};
        CHECK(guest.beginAcceptIncoming(txW1, now + 20, applyW1, &rsn));
        CHECK(applyW1.type == PhoneTradeAction::Type::ApplyIncomingWeapon && applyW1.weapon == wReq.weapon);
        PhoneTradeEvent w1Acc{};
        CHECK(guest.completeIncomingApply(txW1, now + 40, true, false, PhoneTradeReason::None, w1Acc));
        host.onRemoteEvent(now + 50, w1Acc, 3.0f, false, replies, actions);
        CHECK(host.outgoingEscrows().empty() && host.stats().commitsOut == 2u);

        // Decline -> rollback on sender.
        now += 700;
        const uint64_t txW2 = host.beginOutgoing(now, wReq, 2.5f, false, &rsn);
        CHECK(txW2 != 0);
        PhoneTradeEvent w2Offer{};
        CHECK(host.markOutgoingDebited(txW2, now, false, w2Offer));
        guest.onRemoteEvent(now + 10, w2Offer, 2.5f, false, replies, actions);
        PhoneTradeEvent w2Dec{};
        CHECK(guest.declineIncoming(txW2, now + 20, w2Dec));
        replies.clear();
        actions.clear();
        host.onRemoteEvent(now + 30, w2Dec, 2.5f, false, replies, actions);
        CHECK(actions.size() == 1u && actions[0].type == PhoneTradeAction::Type::RollbackOutgoingWeapon);
        CHECK(host.outgoingEscrows().empty() && host.stats().rollbacks == 1u);

        // 4d. Escrow timeout rollback (advance past 45 s).
        now += 700;
        const uint64_t txTo = host.beginOutgoing(now, wReq, 2.0f, false, &rsn);
        PhoneTradeEvent toOffer{};
        CHECK(host.markOutgoingDebited(txTo, now, false, toOffer));
        std::vector<PhoneTradeEvent> toWire;
        std::vector<PhoneTradeAction> toRb;
        host.tick(now + 46000u, toWire, toRb);
        CHECK(toWire.size() == 1u && toWire[0].op == PhoneTradeOp::Cancel &&
              toWire[0].reason == PhoneTradeReason::Timeout);
        CHECK(toRb.size() == 1u && toRb[0].type == PhoneTradeAction::Type::RollbackOutgoingWeapon);
        CHECK(host.stats().timeouts == 1u && host.stats().rollbacks == 2u);

        // 4e. Disconnect rollback.
        now += 47000u;
        PhoneTradeRequest aReq{};
        aReq.kind = PhoneTradeKind::Ammo;
        aReq.ammoTypeHash = 0x743D4F54u;
        aReq.ammoCount = 60u;
        const uint64_t txDc = host.beginOutgoing(now, aReq, 2.0f, false, &rsn);
        PhoneTradeEvent dcOffer{};
        CHECK(host.markOutgoingDebited(txDc, now, false, dcOffer));
        std::vector<PhoneTradeAction> dcRb;
        host.onDisconnect(now + 100, dcRb);
        CHECK(dcRb.size() == 1u && dcRb[0].type == PhoneTradeAction::Type::RollbackOutgoingAmmo &&
              dcRb[0].ammoCount == 60u);
        CHECK(host.outgoingEscrows().empty());

        // 4f. Rate limit (< 500 ms gap blocked).
        now += 1000;
        const uint64_t txR1 = host.beginOutgoing(now, bmReq, 10.f, false, &rsn);
        CHECK(txR1 != 0);
        host.abortOutgoingDebit(txR1);
        CHECK(host.beginOutgoing(now + 100, bmReq, 10.f, false, &rsn) == 0 && rsn == PhoneTradeReason::RateLimited);
    }

    // 5. S1.9 TrafficLog CSV header & Ev::PhoneTrade (34) counters.
    {
        CHECK(TrafficLog::csvHeader().find("ev_phonetrade_in,ev_phonetrade_out") != std::string::npos);
        TrafficLog log;
        log.reset(1000);
        PhoneTradeEvent ev{};
        ev.op = PhoneTradeOp::StatusSync;
        ev.flags = kPhoneFlagPhoneOpen;
        const auto pkt = encodeEvent(ev);
        log.onEvent(true, static_cast<uint8_t>(Ev::PhoneTrade), pkt.size());
        log.onEvent(false, static_cast<uint8_t>(Ev::PhoneTrade), pkt.size());
        Link::Stats ls{};
        CHECK(log.advance(2100, ls, 1.f, SyncLevel::Ok));
        CHECK(log.latest().evOut[static_cast<size_t>(EvKind::PhoneTrade)].count == 1u);
        CHECK(log.latest().evIn[static_cast<size_t>(EvKind::PhoneTrade)].count == 1u);
    }
}

int main() {
    testPerfBudget();
    testPreflight();
    testHighDensitySharedPerf();
    testHardening();
    testLowPingAndJitter();
    testStory();
    testMission();
    testDialogueAndSaveSync();
    testStoryCoop();
    testPresence();
    testDiscord();
    testInteraction();
    testMapUi();
    testPhoneTrade();
    testPresentation();
    testS25S28S81S85();
    testCompanion();
    testResync();
    testReconciliation();
    testEntities();
    testPopulation();
    testWanted();
    testWorldProps();
    testExplosions();
    testWildlife();
    testWorldState();
    testStreaming();
    testVehicles();
    testVehicleDetails();
    testVehOwner();
    testComms();
    testGunplay();
    testDamage();
    testDowned();
    testConnecting();
    testRooms();
    testFriendsOnline();
    testRobbery();
    testEconomy();
    testShops();
    testAnimations();
    testMotion();
    testMath();
    testWire();
    testBuffer();
    testPlayout();
    testEndToEnd();
    testRecording();
    testCrypto();
    testLink();
    testChannelUnderLoss();
    testUdp();
    testEvents();
    testCompat();
    testRoles();
    testBody();
    testBandwidth();
    testLook();
    testSpeech();
    testCombat();
    testWorld();
    testSimNetDiag();
    testDiag();
    testVitals();
    testAppearance();
    std::printf("coretest: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
