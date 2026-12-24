#include "selftest.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <functional>
#include <vector>

#include "game.h"
#include "ghost.h"
#include "vehicles.h"
#include "luzlink/animation.h"
#include "luzlink/compat.h"
#include "luzlink/events.h"
#include "luzlink/link.h"
#include "luzlink/motion.h"
#include "luzlink/udp.h"
#include "luzlink/vehdetail.h"
#include "luzlink/wire.h"

namespace luzlink {

namespace {

constexpr uint64_t kSultan = 0x17E47FD641C94862ull;
constexpr uint64_t kApple = 0x69E30E7FA7364863ull;
constexpr uint32_t kAppleHold = 0x7DACC751u, kAppleBite = 0xC50B23F7u;  // seen in a real session

bool there(Entity e) { return e.valid() && ENTITY::DOES_ENTITY_EXIST(e); }
Vec3 at(Entity e) { return game::fromGame(ENTITY::GET_ENTITY_COORDS(e, FALSE)); }
float handToHead(Entity e) {
    Vec3 hand, head;
    if (!game::bonePos(e, game::kBoneHead, head)) return -1.f;
    if (!game::bonePos(e, game::kBoneRightHand, hand) && !game::bonePos(e, game::kBoneRightGrip, hand)) return -1.f;
    return length(hand - head);
}

// How a thing lies in the hand, raw: the bones and the thing, places and turns, to work out from.
std::string grip(Entity ped, Entity thing) {
    std::string out;
    char b[200];
    for (const int hash : {game::kBoneRightGrip, game::kBoneRightHand, static_cast<int>(0x3331F5D7u)}) {
        const int i = PED::GET_PED_BONE_INDEX(ped, hash);
        if (i < 0) continue;
        const Vec3 p = game::fromGame(ENTITY::GET_WORLD_POSITION_OF_ENTITY_BONE(ped, i));
        const Vec3 r = game::fromGame(ENTITY::_GET_WORLD_ROTATION_OF_ENTITY_BONE(ped, i, FALSE, 2));
        std::snprintf(b, sizeof(b), "bone %08X/%d (%.3f %.3f %.3f | %.3f %.3f %.3f) ", static_cast<unsigned>(hash), i, p.x, p.y, p.z, r.x, r.y, r.z);
        out += b;
    }
    const Vec3 p = at(thing), r = game::fromGame(ENTITY::GET_ENTITY_ROTATION(thing, 2));
    std::snprintf(b, sizeof(b), "thing %016llX (%.3f %.3f %.3f | %.3f %.3f %.3f)", static_cast<unsigned long long>(game::modelOf(thing)), p.x, p.y,
                  p.z, r.x, r.y, r.z);
    return out + b;
}

// The question whether an item interaction could start, and the start itself, with a block whose layout is being looked for.
// A field taken for a pointer faults inside the game: caught here, and that layout is left alone.
int askItem(Entity ped, void* block, bool start) {
    __try {
        return (start ? TASK::_START_ITEM_INTERACTION(ped, reinterpret_cast<Any>(block))
                      : TASK::CAN_START_ITEM_INTERACTION(ped, reinterpret_cast<Any>(block))) ? 1 : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

enum class Verdict { Running, Pass, Fail, Skip };

// The made-up partner: a guest on the same PC.
struct Partner {
    Udp udp;
    Link link;
    EntitySync things{false};
    Pacer pacer;
    AnimationSender poses;
    PedState ped;
    Animation pose;
    Move sentMove = Move::Still;
    uint32_t generation = 0, sentAt = 0, detailAt = 0;
    NetId car = 0;             // the car it sits in
    bool details = false;      // keeps telling how the car is, as one that is driven does
    uint8_t doorsOwned = 0;
    int engine = 1000;
    int doorNews = 0, lastDoor = -1;
    Vec3 hostPos{};
    Move hostMove = Move::Still;
    bool heardHost = false;
    int hostDucks = 0;

    bool start(uint16_t port, uint64_t model, uint32_t now) {
        if (!udp.open(0)) return false;
        PeerInfo me;
        me.session = (static_cast<uint32_t>(GetTickCount64()) * 2654435761u) | 1u;
        me.build = getGameVersion();
        me.hook = getHookVersion();
        me.version = kLinkVersion;
        me.model = model;
        me.name = "Self test";
        ped.model = model;
        link.start(Link::Role::Guest, resolve("127.0.0.1", port), me, now);
        return true;
    }

    void stop() {
        link.stop();
        for (auto& o : link.outbox()) udp.send(o.to, o.data);
        link.outbox().clear();
        udp.close();
    }

    bool connected() const { return link.state() == Link::State::Connected; }
    bool owns(NetId id) const {
        const auto* t = things.find(id);
        return t && t->mine;
    }

    void take(const std::vector<uint8_t>& msg) {
        if (msg.empty()) return;
        VehicleDetailAction door;
        if (decodeEvent(msg, door) && door.op == VehicleDetailOp::DoorToggle) {
            ++doorNews;
            lastDoor = door.index;
            const uint8_t bit = static_cast<uint8_t>(1u << door.index);
            if (door.flags & kVehDetailActActive) doorsOwned |= bit;
            else doorsOwned &= static_cast<uint8_t>(~bit);
            return;
        }
        if (msg[0] == static_cast<uint8_t>(Msg::Ped)) {
            Reader r(msg.data() + 1, msg.size() - 1);
            PedState s;
            if (decode(r, s)) {
                hostPos = s.pos;
                hostMove = s.move;
                heardHost = true;
                if (s.move == Move::Duck) ++hostDucks;
            }
        }
    }

    void tick(uint32_t now) {
        Addr from;
        std::vector<uint8_t> pkt;
        while (udp.receive(from, pkt)) link.onPacket(from, pkt.data(), pkt.size(), now);
        link.tick(now);
        if (link.generation() != generation) {
            generation = link.generation();
            things = EntitySync(false);
            poses = {};
            link.post(encodeEvent(ProfileEvent{"Self test", ped.model, kLinkVersion, false, {}}));
        }
        for (const auto& d : link.inbox()) {
            things.receive(link, d, now);
            take(d.data);
        }
        link.inbox().clear();
        if (connected() && (!sentAt || timeDiff(now, sentAt) >= 33)) {
            sentAt = now ? now : 1u;
            ped.timeMs = now;
            ped.hasModel = true;
            if (motionEdge(sentMove, ped.move)) link.post(encodeEvent(MotionEvent{ped}));
            sentMove = ped.move;
            Writer w;
            encode(ped, w);
            link.send(w.bytes());
            Animation a = pose;
            const Update u = poses.sample(a, now);
            if (u != Update::Quiet) {
                if (u == Update::Edge) link.post(animationPacket(a, true));
                else link.send(animationPacket(a, false));
            }
            if (car && owns(car)) {
                EntityFrame f = things.find(car)->frame;
                f.timeMs = now;
                f.vel = {};
                f.vehFlags |= kVehFlagEngineOn;
                f.seats |= 1u;
                things.update(car, f, false);
                if (details && (!detailAt || timeDiff(now, detailAt) >= 350)) {
                    detailAt = now;
                    VehicleDetailState s;
                    s.timeMs = now;
                    s.netId = car;
                    s.kind = VehicleKind::Car;
                    engine = engine > 700 ? engine - 12 : 1000;
                    s.engineHp = static_cast<int16_t>(engine);
                    s.doorOpenMask = doorsOwned;
                    Writer dw;
                    encode(s, dw);
                    link.send(dw.bytes());
                }
            }
            if (heardHost) things.publish(link, pacer, hostPos, now);
        }
        link.flush(now);
        for (auto& o : link.outbox()) udp.send(o.to, o.data);
        link.outbox().clear();
    }
};

}  // namespace

struct SelfTest::Impl {
    std::wstring dev, trigger, log;
    std::unique_ptr<Partner> other;
    struct Test {
        const char* name;
        uint32_t limitMs;
        std::function<Verdict(Ghost&, uint32_t now, uint32_t t, std::string& note)> step;
    };
    std::vector<Test> tests;
    size_t current = 0;
    bool active = false, begun = false;
    uint32_t startedAt = 0, lookAt = 0, settleAt = 0, saidAt = 0;
    int passed = 0, failed = 0, skipped = 0;

    // What the tests share.
    Vec3 spot{};
    float heading = 0.f;
    float tall = game::kNoHead, low = 9.f;
    float restHand = 9.f, biteHand = 9.f;
    float tookGrip = 9.f;
    bool badCell[32]{};
    // The search for what starts an item interaction so that it stays.
    size_t tryAt = 0;
    int hits = 0, subStep = 0;
    bool tryBegun = false;
    Entity stranger{}, bottle{};
    Entity firstPack{};
    int heDrags = 0, heDragged = 0, meDragged = 0;
    int samples = 0, lowSamples = 0, unknown = 0, step = 0;
    std::string trace, lastSeen;
    uint32_t stepAt = 0;
    Entity car{};
    NetId carId = 0;

    void write(const char* fmt, ...) {
        char b[700];
        va_list a;
        va_start(a, fmt);
        std::vsnprintf(b, sizeof(b), fmt, a);
        va_end(a);
        logLine((std::string("LuzLink: SELFTEST ") + b).c_str());
        if (FILE* f = _wfsopen(log.c_str(), L"a", _SH_DENYNO)) {
            SYSTEMTIME t;
            GetLocalTime(&t);
            std::fprintf(f, "[%02d:%02d:%02d] %s\n", t.wHour, t.wMinute, t.wSecond, b);
            std::fclose(f);
        }
    }

    static std::string say(const char* fmt, ...) {
        char b[600];
        va_list a;
        va_start(a, fmt);
        std::vsnprintf(b, sizeof(b), fmt, a);
        va_end(a);
        return b;
    }

    Entity figure(Ghost& g) const { return g.testFigure(); }

    void stand() {
        other->ped.pos = spot;
        other->ped.vel = {};
        other->ped.heading = heading;
        other->ped.move = Move::Still;
        other->ped.seat = kNoSeat;
        other->ped.vehicle = 0;
        other->ped.sharedVehicle = false;
        other->pose = {};
    }

    bool calm = false;
    // The police would arrest the player before the button is pressed.
    void calmPolice(bool on) {
        if (on == calm) return;
        calm = on;
        PLAYER::SET_POLICE_IGNORE_PLAYER(game::activeLocalPed(), on ? TRUE : FALSE);
    }

    void build(bool all) {
        tests.clear();
        tests.push_back({"join: the partner connects and its figure appears", 45000,
                         [this](Ghost& g, uint32_t now, uint32_t t, std::string& note) {
                             if (step == 0) {
                                 const Entity me = game::activeLocalPed();
                                 heading = ENTITY::GET_ENTITY_HEADING(me);
                                 spot = at(me) + Vec3{std::cos(heading) * 2.5f, std::sin(heading) * 2.5f, 0.f};
                                 if (!g.host()) return note = "could not open a session", Verdict::Fail;
                                 other = std::make_unique<Partner>();
                                 const uint64_t mine = game::modelOf(me);
                                 if (!other->start(g.hostPort(), mine == game::kLeadA ? game::kLeadB : game::kLeadA, now))
                                     return note = "no socket for the partner", Verdict::Fail;
                                 stand();
                                 step = 1;
                             }
                             if (!there(figure(g))) return Verdict::Running;
                             if (step == 1) step = 2, stepAt = now;
                             if (timeDiff(now, stepAt) < 8000) return Verdict::Running;
                             note = say("after %.1f s, held for 8 s", (t - 8000) / 1000.f);
                             return Verdict::Pass;
                         }});
        tests.push_back({"stand: the figure is where the partner is", 9000,
                         [this](Ghost& g, uint32_t, uint32_t t, std::string& note) {
                             stand();
                             if (t < 4000) return Verdict::Running;
                             const Entity f = figure(g);
                             if (!there(f)) return note = "the figure is gone", Verdict::Fail;
                             tall = game::headHeight(f);
                             const float off = lengthXY(at(f) - spot);
                             note = say("%.2f m off, head %.2f m above the middle, visible %d", off, tall, ENTITY::IS_ENTITY_VISIBLE(f) ? 1 : 0);
                             return off < 1.5f && ENTITY::IS_ENTITY_VISIBLE(f) ? Verdict::Pass : Verdict::Fail;
                         }});
        auto crouch = [this](Ghost& g, uint32_t t, bool walking, std::string& note) {
            const Entity f = figure(g);
            if (!there(f)) return note = "the figure is gone", Verdict::Fail;
            if (!game::headKnown(tall)) return note = "the head's height cannot be read", Verdict::Skip;
            stand();
            other->ped.move = Move::Duck;
            if (walking) {
                const float along = std::sin(t / 2500.f) * 3.f, speed = std::cos(t / 2500.f) * 1.2f;
                const Vec3 ahead{-std::sin(heading), std::cos(heading), 0.f};
                other->ped.pos = spot + ahead * along;
                other->ped.vel = ahead * speed;
            }
            if (t > 2500 && t < 7000) {
                const float h = game::headHeight(f);
                ++samples;
                if (game::headKnown(h)) low = std::min(low, h);
                else ++unknown;
                if (game::headKnown(h) && h < tall * 0.86f) ++lowSamples;
            }
            if (t < 7000) return Verdict::Running;
            if (t < 7100) stand();
            if (t < 9500) return stand(), Verdict::Running;
            const float after = game::headHeight(f);
            note = say("low in %d of %d looks (%d unreadable), lowest %.2f m (standing %.2f), up again %.2f m, %.2f m off", lowSamples, samples, unknown, low, tall,
                       after, lengthXY(at(f) - spot));
            return samples && lowSamples * 10 >= samples * 6 && after > tall * 0.9f ? Verdict::Pass : Verdict::Fail;
        };
        tests.push_back({"crouch: the figure crouches and gets up", 12000,
                         [crouch](Ghost& g, uint32_t, uint32_t t, std::string& note) { return crouch(g, t, false, note); }});
        tests.push_back({"crouch walk: the figure walks crouched", 12000,
                         [crouch](Ghost& g, uint32_t, uint32_t t, std::string& note) { return crouch(g, t, true, note); }});
        tests.push_back({"own crouch: this player's crouching is told", 9000,
                         [this](Ghost&, uint32_t, uint32_t t, std::string& note) {
                             const Entity me = game::activeLocalPed();
                             stand();
                             if (step == 0) {
                                 step = 1;
                                 other->hostDucks = 0;
                                 restHand = game::headHeight(me);
                                 TASK::TASK_SET_CROUCH_MOVEMENT(me, 1, TRUE);
                             }
                             if (const float h = game::headHeight(me); game::headKnown(h)) low = std::min(low, h);
                             if (t < 4500) return Verdict::Running;
                             TASK::TASK_SET_CROUCH_MOVEMENT(me, 0, FALSE);
                             if (t < 6500) return Verdict::Running;
                             note = say("head %.2f m standing, lowest %.2f m, told %d times", restHand, low, other->hostDucks);
                             if (low > restHand * 0.86f) return note += "; the game did not make this player crouch", Verdict::Skip;
                             return other->hostDucks > 20 ? Verdict::Pass : Verdict::Fail;
                         }});
        tests.push_back({"eat: a bite brings the hand to the mouth", 14000,
                         [this](Ghost& g, uint32_t, uint32_t t, std::string& note) {
                             const Entity f = figure(g);
                             if (!there(f)) return note = "the figure is gone", Verdict::Fail;
                             stand();
                             const bool bite = t > 6000 && (t / 1000) % 3 == 0;
                             other->pose.pose = t < 11000 ? Pose::Item : Pose::Off;
                             if (t < 11000) {
                                 other->pose.key = bite ? kAppleBite : kAppleHold;
                                 other->pose.propModel = kApple;
                                 other->pose.propSlot = 1;
                                 other->pose.hasGrip = true;  // measured in the player's hand, 2026-12-23
                                 other->pose.grip = {0.084f, 0.053f, -0.052f};
                                 other->pose.gripRot = {-0.963f, 0.846f, -1.146f};
                                 other->pose.reach = bite ? 1 : 0;  // the hand before the mouth
                                 other->pose.reachRight = {0.08f, 0.3f, 0.52f};
                             }
                             if (t > 4000 && step == 0 && there(g.testProp())) {
                                 step = 1;
                                 Vec3 lies, turned;
                                 if (game::gripOf(f, 1, g.testProp(), lies, turned)) {
                                     tookGrip = length(lies - Vec3{0.084f, 0.053f, -0.052f});
                                     write("  the apple lies at %.3f %.3f %.3f (%.3f m off), turned %.2f %.2f %.2f", lies.x, lies.y, lies.z, tookGrip,
                                           turned.x, turned.y, turned.z);
                                 }
                             }
                             const float d = handToHead(f);
                             if (d < 0.f) return note = "the bones cannot be read", Verdict::Skip;
                             if (t > 3000 && t < 5500) restHand = std::min(restHand, d);
                             if (bite) biteHand = std::min(biteHand, d);
                             if (t < 12500) return Verdict::Running;
                             note = say("hand to head: %.2f m holding, %.2f m biting; apple %.3f m off its place", restHand, biteHand, tookGrip);
                             return tookGrip < 0.015f && biteHand < 0.34f && biteHand < restHand - 0.1f ? Verdict::Pass : Verdict::Fail;
                         }});
        tests.push_back({"pack: a pack in the left hand, a bottle taken out of it, drunk and thrown", 26000,
                         [this](Ghost& g, uint32_t now, uint32_t t, std::string& note) {
                             const Entity f = figure(g);
                             if (!there(f)) return note = "the figure is gone", Verdict::Fail;
                             stand();
                             Animation& p = other->pose;  // as seen on 2026-12-24
                             constexpr uint64_t kPack = 0x22CABB3E8390326Eull, kBottle = 0x2A96DD16C7BC27D2ull, kOpened = 0x9235C66727DBCF02ull;
                             if (t < 24000) {
                                 p.pose = Pose::Item;
                                 p.propModel = t < 5000 || t >= 19000 ? kPack : t < 9000 ? kBottle : kOpened;
                                 p.propSlot = t < 5000 || t >= 19000 ? 2 : 1;
                                 p.offModel = p.propSlot == 1 ? kPack : 0;
                                 if (t > 3500 && t < 6000) p.reach = 3, p.reachRight = {-0.05f, 0.32f, 0.08f}, p.reachLeft = {-0.12f, 0.3f, 0.05f};
                                 if (t > 10000 && t < 14000) p.reach = 1, p.reachRight = {0.08f, 0.3f, 0.52f};
                                 if (t > 17000 && t < 19000) {
                                     p.propItem = game::kThrownBottle;
                                     p.reach = 1;
                                     p.reachRight = {0.3f, t < 18500 ? -0.1f : 0.5f, 0.5f};
                                 }
                             }
                             const Entity left = g.testProp(2), right = g.testProp(1);
                             if (t > 4000 && t < 4900 && there(left)) firstPack = left;
                             if (t > 7000 && t < 18500) {
                                 ++samples;
                                 Vec3 hand;
                                 if (there(left) && left == firstPack && game::bonePos(f, static_cast<int>(0xA49BBD43u), hand) && length(at(left) - hand) < 0.5f)
                                     ++lowSamples;
                             }
                             if (t > 7500 && t < 8800 && there(right)) step |= 1;
                             if (t > 9000 && t < 10500 && !there(right)) ++unknown;
                             if (t > 11500 && t < 14000) biteHand = std::min(biteHand, handToHead(f));
                             if (t > 20000 && !there(right) && there(left) && left == firstPack) step |= 2;
                             (void)now;
                             if (t < 25000) return Verdict::Running;
                             note = say("the same pack held in %d of %d looks, bottle %d, hand empty while it is opened in %d looks, hand to head %.2f m, "
                                        "after the throw the pack only: %d",
                                        lowSamples, samples, step & 1, unknown, biteHand, step >> 1 & 1);
                             return samples && lowSamples >= samples - 8 && step == 3 && biteHand < 0.4f ? Verdict::Pass : Verdict::Fail;
                         }});
        tests.push_back({"item: how a bottle is started on the figure", 180000,
                         [this](Ghost& g, uint32_t, uint32_t, std::string& note) {
                             const Entity f = figure(g);
                             if (!there(f)) return note = "the figure is gone", Verdict::Fail;
                             stand();
                             // The bottle's id and its states, read from the player on 2026-12-24: held, drunk from.
                             constexpr uint32_t kItem = 0x367DE062u, kHeld = 0x65D42F41u, kDrink = 0x950ADFC2u;
                             constexpr int kCells = 32;  // of 4 bytes
                             alignas(16) static uint32_t block[128];
                             for (int n = 0; n < 6; ++n) {
                                 // step: 0 empty, then the id alone in each place, then the id and a state in each two places.
                                 const int one = step - 1, two = step - 1 - kCells;
                                 if (two >= kCells * kCells * 2) {
                                     note = say("%d layouts asked, %d said yes, %d faulted", step, samples, unknown);
                                     return samples ? Verdict::Pass : Verdict::Fail;
                                 }
                                 std::fill(std::begin(block), std::end(block), 0u);
                                 int i = -1, j = -1;
                                 if (step > 0 && one < kCells) i = one;
                                 if (two >= 0) i = two / 2 / kCells, j = two / 2 % kCells;
                                 const uint32_t state = two >= 0 && two % 2 ? kDrink : kHeld;
                                 ++step;
                                 if (i >= 0 && i == j) continue;
                                 if (i >= 0 && (badCell[i] || (j >= 0 && badCell[j]))) continue;
                                 if (i >= 0) block[i] = kItem;
                                 if (j >= 0) block[j] = state;
                                 const int answer = askItem(f, block, false);
                                 if (answer < 0) {
                                     ++unknown;
                                     badCell[j >= 0 ? j : i < 0 ? 0 : i] = true;
                                     write("  faulted: id at %d, state at %d", i * 4, j * 4);
                                 }
                                 if (step <= 1) write("  an empty block: %d", answer);
                                 if (answer == 1 && ++samples <= 24) write("  yes: id at %d, state %08X at %d", i * 4, j >= 0 ? state : 0, j * 4);
                             }
                             return Verdict::Running;
                         }});
        tests.push_back({"drink: the figure takes a bottle and drinks, the game's own way", 60000,
                         [this](Ghost& g, uint32_t now, uint32_t t, std::string& note) {
                             const Entity f = figure(g);
                             if (!there(f)) return note = "the figure is gone", Verdict::Fail;
                             stand();
                             constexpr uint32_t kItem = 0x367DE062u, kHeld = 0x65D42F41u, kDrink = 0x950ADFC2u;
                             alignas(16) static uint32_t block[128];
                             const auto start = [&](uint32_t state) {
                                 std::fill(std::begin(block), std::end(block), 0u);
                                 block[1] = state;   // found by asking, 2026-12-24
                                 block[15] = kItem;
                                 const int can = askItem(f, block, false);
                                 const int did = can == 1 ? askItem(f, block, true) : -2;
                                 write("  %.1f s: start with %08X: could %d, did %d", t / 1000.f, state, can, did);
                             };
                             // What the game says he does, whenever that changes.
                             const uint32_t state = static_cast<uint32_t>(TASK::GET_ITEM_INTERACTION_STATE(f));
                             const bool runs = TASK::IS_PED_RUNNING_TASK_ITEM_INTERACTION(f, FALSE) != FALSE;
                             const Entity right = ENTITY::_GET_PED_RIGHT_HAND_ENTITY(f), left = ENTITY::_GET_PED_LEFT_HAND_ENTITY(f);
                             const std::string is = say("state %08X, running %d, right %016llX, left %016llX", state, runs ? 1 : 0,
                                                        there(right) ? static_cast<unsigned long long>(game::modelOf(right)) : 0ull,
                                                        there(left) ? static_cast<unsigned long long>(game::modelOf(left)) : 0ull);
                             if (is != lastSeen && samples < 60) {
                                 ++samples;
                                 lastSeen = is;
                                 write("  %.1f s: %s", t / 1000.f, is.c_str());
                             }
                             if (runs) ++lowSamples;
                             if (state == kDrink) ++unknown;
                             const float d = handToHead(f);
                             if (d >= 0.f && state == kDrink) biteHand = std::min(biteHand, d);
                             if (d >= 0.f && state != kDrink) restHand = std::min(restHand, d);
                             // 2 s: takes it. 8 s and 18 s: drinks. 28 s: away with it, and started once more, drinking at once.
                             if (step == 0 && t > 2000) step = 1, start(kHeld);
                             if (step == 1 && t > 8000) step = 2, TASK::_SET_ITEM_INTERACTION_STATE(f, kDrink, 0.f);
                             if (step == 2 && t > 18000) step = 3, TASK::_SET_ITEM_INTERACTION_STATE(f, kDrink, 0.f);
                             if (step == 3 && t > 28000) step = 4, TASK::CLEAR_PED_TASKS_IMMEDIATELY(f, FALSE, FALSE);
                             if (step == 4 && t > 31000) step = 5, start(kDrink);
                             if (step == 5 && t > 41000) step = 6, TASK::CLEAR_PED_TASKS_IMMEDIATELY(f, FALSE, FALSE);
                             (void)now;
                             if (t < 43000) return Verdict::Running;
                             note = say("running in %d looks, drinking in %d; hand to head %.2f m at rest, %.2f m drinking", lowSamples, unknown, restHand, biteHand);
                             return lowSamples > 20 && unknown > 20 ? Verdict::Pass : Verdict::Fail;
                         }});
        tests.push_back({"why: which order keeps the figure from holding a bottle", 160000,
                         [this](Ghost& g, uint32_t now, uint32_t t, std::string& note) {
                             const Entity f = figure(g), me = game::activeLocalPed();
                             if (!there(f)) return note = "the figure is gone", Verdict::Fail;
                             stand();
                             constexpr uint32_t kItem = 0x367DE062u, kHeld = 0x65D42F41u, kDrink = 0x950ADFC2u;
                             // PROP: 0 no bottle anywhere, 1 its models only loaded, 2 a bottle lies beside him.
                             struct Way {
                                 const char* name;
                                 int who, prop;  // 0 the figure, 1 the stranger
                                 int order;      // what LuzLink does to the figure, tried on the stranger
                             };
                             static constexpr Way kWays[] = {
                                 {"stranger, no bottle anywhere", 1, 0, 0}, {"stranger, bottle models loaded", 1, 1, 0},
                                 {"stranger, a bottle beside him", 1, 2, 0}, {"figure as in the mod, models loaded", 0, 1, 0},
                                 {"figure as in the mod, a bottle beside him", 0, 2, 0}, {"figure without orders, a bottle beside him", 0, 2, 13},
                                 {"stranger, keeps his task", 1, 2, 1}, {"stranger, no ragdoll", 1, 2, 2}, {"stranger, invincible", 1, 2, 3},
                                 {"stranger, move blend ratio every tick", 1, 2, 4}, {"stranger, desired heading every tick", 1, 2, 5},
                                 {"stranger, stand still after 1 s", 1, 2, 7}, {"stranger, walks after 1 s", 1, 2, 8},
                                 {"stranger, never knocked off vehicles", 1, 2, 11}, {"figure without orders, then with", 0, 2, 14},
                                 {"stranger, a bottle beside him, drinks", 1, 2, 16}, {"figure without orders, drinks", 0, 2, 15}};
                             constexpr int kCount = static_cast<int>(std::size(kWays));
                             if (step == 0) {
                                 step = 1;
                                 hits = 0;
                                 tryAt = 0;
                                 tryBegun = false;
                                 const float h = ENTITY::GET_ENTITY_HEADING(me);
                                 const Vec3 ahead = at(me) + Vec3{-std::sin(h) * 2.5f, std::cos(h) * 2.5f, 0.f};
                                 spawnPed(game::kLeadB, game::toGame(ahead), h + 3.14f, &stranger);
                                 if (there(stranger)) {
                                     ENTITY::SET_ENTITY_AS_MISSION_ENTITY(stranger, TRUE, TRUE);
                                     ENTITY::SET_ENTITY_VISIBLE(stranger, TRUE);
                                     ENTITY::SET_ENTITY_ALPHA(stranger, 255, FALSE);
                                     PED::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(stranger, TRUE);
                                 }
                             }
                             if (t < 2500) return Verdict::Running;
                             const int way = static_cast<int>(tryAt);
                             if (way >= kCount) {
                                 game::Puppet::testPaused = false;
                                 note = say("%d of %d ways hold", hits, kCount);
                                 return Verdict::Pass;
                             }
                             const Entity who = kWays[way].who ? stranger : f;
                             const int order = kWays[way].order;
                             constexpr uint64_t kModels[] = {0x9235C66727DBCF02ull, 0x2A96DD16C7BC27D2ull};
                             const bool drinks = order == 15 || order == 16;
                             if (!there(who)) return ++tryAt, Verdict::Running;
                             if (!tryBegun) {
                                 tryBegun = true;
                                 stepAt = now;
                                 subStep = 0;
                                 PED::SET_PED_KEEP_TASK(stranger, order == 1);
                                 PED::SET_PED_CAN_RAGDOLL(stranger, order != 2);
                                 ENTITY::SET_ENTITY_INVINCIBLE(stranger, order == 3);
                                 if (order == 6) TASK::TASK_STAND_STILL(who, 500);
                                 if (order == 11) PED::SET_PED_CAN_BE_KNOCKED_OFF_VEHICLE(who, 1);
                                 game::Puppet::testPaused = order >= 13 && order <= 15;
                                 if (kWays[way].prop < 2 && there(bottle)) game::deleteEntity(bottle), bottle = {};
                                 if (kWays[way].prop == 2) {
                                     if (there(bottle)) game::deleteEntity(bottle);
                                     bottle = {};
                                     spawnObject(kModels[0], game::toGame(at(who) + Vec3{0.6f, 0.f, 0.f}), &bottle);
                                 }
                             }
                             const int32_t since = timeDiff(now, stepAt);
                             if (order == 4) TASK::SET_PED_DESIRED_MOVE_BLEND_RATIO(who, 0.f);
                             if (order == 5) PED::SET_PED_DESIRED_HEADING(who, ENTITY::GET_ENTITY_HEADING(who));
                             if (kWays[way].prop) for (const uint64_t m : kModels) game::prewarmModel64(m, now);
                             if (subStep == 0 && since > 1200) {
                                 subStep = 1;
                                 alignas(16) static uint32_t block[128];
                                 std::fill(std::begin(block), std::end(block), 0u);
                                 block[1] = kHeld;
                                 block[15] = kItem;
                                 const int can = askItem(who, block, false);
                                 const int did = askItem(who, block, true);
                                 trace = say("could %d, did %d, bottle %d", can, did, there(bottle) ? 1 : 0);
                             }
                             if (subStep == 1 && since > 2600) {
                                 subStep = 2;
                                 trace += TASK::IS_PED_RUNNING_TASK_ITEM_INTERACTION(who, FALSE) ? ", ran" : ", did not run";
                                 if (order == 7) TASK::TASK_STAND_STILL(who, 500);
                                 if (order == 8) TASK::TASK_GO_TO_COORD_ANY_MEANS(who, game::toGame(at(who) + Vec3{4.f, 0.f, 0.f}), 1.f, Entity{}, FALSE, 0, 0.f);
                                 if (order == 9) ENTITY::SET_ENTITY_VELOCITY(who, Vector3{});
                                 if (order == 10) WEAPON::SET_CURRENT_PED_WEAPON(who, WEAPON::_GET_DEFAULT_UNARMED_WEAPON_HASH(who), TRUE, 0, FALSE, FALSE, 0);
                                 if (order == 14) game::Puppet::testPaused = false;
                                 if (drinks) TASK::_SET_ITEM_INTERACTION_STATE(who, kDrink, 0.f);
                             }
                             if (drinks && subStep == 2 && TASK::GET_ITEM_INTERACTION_STATE(who) == static_cast<int>(kDrink)) ++samples;
                             if (since < (drinks ? 13000 : 4200)) return Verdict::Running;
                             const bool runs = TASK::IS_PED_RUNNING_TASK_ITEM_INTERACTION(who, FALSE) != FALSE;
                             const Entity right = ENTITY::_GET_PED_RIGHT_HAND_ENTITY(who);
                             if (runs) ++hits;
                             write("  %s %s: %s, at the end running %d, state %08X, right hand %016llX%s", runs ? "HOLDS" : "drops", kWays[way].name, trace.c_str(), runs ? 1 : 0,
                                   static_cast<unsigned>(TASK::GET_ITEM_INTERACTION_STATE(who)), there(right) ? static_cast<unsigned long long>(game::modelOf(right)) : 0ull,
                                   drinks ? say(", drinking in %d looks", samples).c_str() : "");
                             samples = 0;
                             TASK::CLEAR_PED_TASKS_IMMEDIATELY(who, FALSE, FALSE);
                             tryBegun = false;
                             ++tryAt;
                             return Verdict::Running;
                         }});
        tests.push_back({"car: the partner sits at the wheel of a shared car", 25000,
                         [this](Ghost& g, uint32_t now, uint32_t t, std::string& note) {
                             if (step == 0) {
                                 const Vec3 ahead{-std::sin(heading), std::cos(heading), 0.f};
                                 const Vec3 p = at(game::activeLocalPed()) + ahead * 5.f + Vec3{0.f, 0.f, 0.4f};
                                 Entity made{};
                                 if (!spawnVehicle(kSultan, game::toGame(p), heading + 1.57f, &made) || !there(made))
                                     return note = "no room for a car here", Verdict::Skip;
                                 car = made;
                                 ENTITY::SET_ENTITY_AS_MISSION_ENTITY(car, TRUE, TRUE);
                                 carId = g.testShare(car, now);
                                 if (!carId) return note = "the car could not be shared", Verdict::Fail;
                                 step = 1;
                                 stepAt = now;
                             }
                             stand();
                             if (timeDiff(now, stepAt) < 1500) return Verdict::Running;
                             ride();
                             const bool in = VEHICLE::GET_PED_IN_VEHICLE_SEAT(car, -1) == figure(g);
                             if (step == 1 && in) step = 2, stepAt = now;
                             if (step == 2 && timeDiff(now, stepAt) > 2500) {
                                 note = say("in the seat after %.1f s, still there: %d", (t - 4000) / 1000.f, in ? 1 : 0);
                                 return in ? Verdict::Pass : Verdict::Fail;
                             }
                             return Verdict::Running;
                         }});
        tests.push_back({"owner: the car goes over to the partner", 12000,
                         [this](Ghost& g, uint32_t now, uint32_t t, std::string& note) {
                             if (!carId) return note = "no car", Verdict::Skip;
                             ride();
                             if (!other->owns(carId) && (!stepAt || timeDiff(now, stepAt) >= 1000)) stepAt = now, samples += other->things.request(other->link, carId) ? 1 : 0;
                             if (!other->owns(carId)) {
                                 const auto* s = other->things.find(carId);
                                 note = say("asked %d times; partner: known %d, shown %d, pinned %d, asking %d; ", samples, s ? 1 : 0,
                                            s && s->visible ? 1 : 0, s && s->pinned ? 1 : 0, s && s->asking ? 1 : 0) + g.testHandover(carId);
                                 return Verdict::Running;
                             }
                             other->car = carId;
                             note = say("after %.1f s", t / 1000.f);
                             return Verdict::Pass;
                         }});
        auto board = [this](Ghost& g, uint32_t now, uint32_t t, bool wanted, std::string& note) {
            if (!carId || !there(car)) return note = "no car", Verdict::Skip;
            ride();
            const Entity me = game::activeLocalPed(), f = figure(g);
            if (step == 0) {
                step = 1;
                if (wanted) PLAYER::VI_RAISE_PLAYER_WANTED_LEVEL(me, 1);
                stepAt = now;
            }
            if (step == 1 && timeDiff(now, stepAt) > 800) {
                step = 2;
                // With stars the game goes for the wheel and drags people out (8): so does this. Otherwise the free seat.
                TASK::CLEAR_PED_TASKS(me, FALSE, FALSE);
                TASK::TASK_ENTER_VEHICLE(me, car, 10000, wanted ? -1 : 0, 2.f, wanted ? 9 : 1);
            }
            const Entity driver = VEHICLE::GET_PED_IN_VEHICLE_SEAT(car, -1);
            if (step >= 2 && driver != f) ++samples;
            const int seat = game::seatOf(me, car);
            {
                char b[96];
                const bool getting = PED::IS_PED_GETTING_INTO_A_VEHICLE(me) != FALSE;
                std::snprintf(b, sizeof(b), "[%s%s seat %d, aim %d, %.0f m]", getting ? "getting in" : "not getting in",
                              PED::IS_PED_JACKING(me) ? ", dragging" : "", seat, getting ? PED::GET_SEAT_PED_IS_TRYING_TO_ENTER(me) : -9, length(at(me) - at(car)));
                if (trace.size() < 220 && (trace.size() < std::strlen(b) || trace.compare(trace.size() - std::strlen(b), std::string::npos, b) != 0))
                    trace += b;
            }
            if (step == 2 && seat >= 0) step = 3, stepAt = now;
            if (step == 3 && timeDiff(now, stepAt) > 3000) {
                if (wanted) PLAYER::CLEAR_PLAYER_WANTED_LEVEL(me);
                note = say("you in seat %d, partner at the wheel: %d, out of it in %d looks", seat, driver == f ? 1 : 0, samples);
                return seat >= 0 && driver == f ? Verdict::Pass : Verdict::Fail;
            }
            if (t > 14000) {
                if (wanted) PLAYER::CLEAR_PLAYER_WANTED_LEVEL(me);
                note = say("you in seat %d, partner at the wheel: %d, out of it in %d looks %s", seat, driver == f ? 1 : 0, samples, trace.c_str());
                return Verdict::Fail;
            }
            return Verdict::Running;
        };
        tests.push_back({"seat: getting in beside the partner", 16000,
                         [board](Ghost& g, uint32_t now, uint32_t t, std::string& note) { return board(g, now, t, false, note); }});
        tests.push_back({"door: every move of your door is told while the car reports", 16000,
                         [this](Ghost&, uint32_t now, uint32_t t, std::string& note) {
                             const Entity me = game::activeLocalPed();
                             if (!carId || !there(car)) return note = "no car", Verdict::Skip;
                             if (game::seatOf(me, car) < 0) {
                                 if (t > 1500) return note = "not in the car", Verdict::Skip;
                                 ride();
                                 PED::SET_PED_INTO_VEHICLE(me, car, 0);
                                 return Verdict::Running;
                             }
                             ride();
                             other->details = true;
                             if (t < 2000) return other->doorNews = 0, Verdict::Running;
                             if (step < 10 && (!stepAt || timeDiff(now, stepAt) >= 1100)) {
                                 stepAt = now;
                                 if (step % 2 == 0) VEHICLE::SET_VEHICLE_DOOR_OPEN(car, 2, FALSE, FALSE);
                                 else VEHICLE::SET_VEHICLE_DOOR_SHUT(car, 2, FALSE);
                                 ++step;
                             }
                             if (step < 10 || timeDiff(now, stepAt) < 1500) return Verdict::Running;
                             other->details = false;
                             note = say("moved 10 times, told %d times, last door %d", other->doorNews, other->lastDoor);
                             return other->doorNews >= 9 && other->doorNews <= 11 && other->lastDoor == 2 ? Verdict::Pass : Verdict::Fail;
                         }});
        tests.push_back({"ride: a star while you sit beside the partner", 20000,
                         [this](Ghost& g, uint32_t now, uint32_t t, std::string& note) {
                             const Entity me = game::activeLocalPed(), f = figure(g);
                             if (!carId || !there(car) || game::seatOf(me, car) < 0) {
                                 if (step == 0) return note = "not in the car", Verdict::Skip;
                             }
                             ride();
                             if (step == 0) {
                                 step = 1;
                                 calmPolice(true);
                                 PLAYER::VI_RAISE_PLAYER_WANTED_LEVEL(me, 1);
                             }
                             if (PED::IS_PED_JACKING(me)) ++lowSamples;
                             if (VEHICLE::GET_PED_IN_VEHICLE_SEAT(car, -1) != f) ++samples;
                             if (game::seatOf(me, car) < 0) ++unknown;
                             if (t < 12000) return Verdict::Running;
                             PLAYER::CLEAR_PLAYER_WANTED_LEVEL(me);
                             calmPolice(false);
                             note = say("dragging in %d looks, partner off the wheel in %d, you out of your seat in %d; now you in seat %d", lowSamples,
                                        samples, unknown, game::seatOf(me, car));
                             return samples <= 2 && unknown <= 2 && lowSamples <= 4 && game::seatOf(me, car) >= 0 ? Verdict::Pass : Verdict::Fail;
                         }});
        // Which way keeps the game from having the passenger throw the driver out: each for a few seconds. Tried before and no
        // help (2026-12-24): SET_PED_CAN_BE_DRAGGED_OUT, the seat preference with 0, 1 and 4.
        static constexpr const char* kTrials[] = {
            "trial1: a star, he is the car's exclusive driver", "trial2: a star, his door is locked",
            "trial3: a star, all doors locked from inside",     "trial4: a star, he is in your group",
            "trial5: a star, exclusive driver and in your group"};
        for (int i = 1; i <= 5; ++i)
            tests.push_back({kTrials[i - 1], 14000, [this, i](Ghost& g, uint32_t now, uint32_t t, std::string& note) {
                                 const Entity me = game::activeLocalPed(), f = figure(g);
                                 if (!carId || !there(car) || !there(f)) return note = "no car", Verdict::Skip;
                                 ride();
                                 const int seat = game::seatOf(me, car);
                                 const auto apply = [&](bool on) {
                                     if (i == 1 || i == 5) VEHICLE::SET_VEHICLE_EXCLUSIVE_DRIVER(car, on ? f : Entity{}, 0);
                                     if (i == 2) VEHICLE::SET_VEHICLE_INDIVIDUAL_DOORS_LOCKED(car, 0, on ? 2 : 1);
                                     if (i == 3) VEHICLE::SET_VEHICLE_DOORS_LOCKED(car, on ? 4 : 1);
                                     if (i == 4 || i == 5) {
                                         const Entity group = PED::GET_PED_GROUP_INDEX(me);
                                         if (on && group.valid()) PED::SET_PED_AS_GROUP_MEMBER(f, group);
                                         if (on) trace += group.valid() ? ", group set" : ", you have no group";
                                         if (!on) PED::REMOVE_PED_FROM_GROUP(f);
                                     }
                                 };
                                 if (step == 0) {  // everybody seated, then a moment of quiet
                                     step = 1;
                                     game::VehicleController::rideTrial = i;
                                     TASK::CLEAR_PED_TASKS_IMMEDIATELY(me, FALSE, FALSE);
                                     PED::SET_PED_INTO_VEHICLE(me, car, 0);
                                     return Verdict::Running;
                                 }
                                 if (step == 1 && t > 1200) step = 2, apply(true);
                                 if (t < 2000) return Verdict::Running;
                                 if (step == 2) {
                                     step = 3;
                                     stepAt = now;
                                     calmPolice(true);
                                     PLAYER::VI_RAISE_PLAYER_WANTED_LEVEL(me, 1);
                                 }
                                 ++samples;
                                 const bool drags = PED::IS_PED_JACKING(me) != FALSE;
                                 if (drags) ++lowSamples;
                                 if (PED::IS_PED_JACKING(f)) ++heDrags;
                                 if (PED::IS_PED_BEING_JACKED(f)) ++heDragged;
                                 if (PED::IS_PED_BEING_JACKED(me)) ++meDragged;
                                 if (VEHICLE::GET_PED_IN_VEHICLE_SEAT(car, -1) != f || seat != 0) ++unknown;
                                 if (drags && step == 3) step = 4, trace += say(", first after %.1f s", timeDiff(now, stepAt) / 1000.f);
                                 if (t < 9000) return Verdict::Running;
                                 PLAYER::CLEAR_PLAYER_WANTED_LEVEL(me);
                                 apply(false);
                                 game::VehicleController::rideTrial = -1;
                                 note = say("of %d looks: you drag %d, you are dragged %d; he drags %d, he is dragged %d; out of the seat %d%s", samples,
                                            lowSamples, meDragged, heDrags, heDragged, unknown, trace.c_str());
                                 return lowSamples == 0 && heDrags == 0 && meDragged == 0 && unknown == 0 ? Verdict::Pass : Verdict::Fail;
                             }});
        tests.push_back({"out: you get out again and stand", 15000,
                         [this](Ghost&, uint32_t now, uint32_t, std::string& note) {
                             const Entity me = game::activeLocalPed();
                             if (!carId) return note = "no car", Verdict::Skip;
                             ride();
                             if (step == 0) step = 1, TASK::TASK_LEAVE_VEHICLE(me, car, 0, Entity{}, 0, 0);
                             if (PED::IS_PED_IN_ANY_VEHICLE(me, FALSE, FALSE, FALSE)) return Verdict::Running;
                             if (step == 1) step = 2, stepAt = now;
                             if (timeDiff(now, stepAt) < 4000) return Verdict::Running;
                             note = say("told as crouching afterwards: %d", other->hostMove == Move::Duck ? 1 : 0);
                             return other->hostMove == Move::Duck ? Verdict::Fail : Verdict::Pass;
                         }});
        tests.push_back({"phone: the figure takes out its phone", 14000,
                         [this](Ghost& g, uint32_t, uint32_t t, std::string& note) {
                             const Entity f = figure(g);
                             if (!there(f)) return note = "the figure is gone", Verdict::Fail;
                             stand();
                             other->ped.pos = at(game::activeLocalPed()) + Vec3{std::cos(heading) * 2.5f, std::sin(heading) * 2.5f, 0.f};
                             if (t < 5000 && PED::IS_PED_IN_ANY_VEHICLE(f, FALSE, FALSE, FALSE)) return Verdict::Running;
                             if (t > 2500 && t < 9000) other->pose.pose = Pose::Phone, other->pose.key = 1;
                             if (t > 4000 && t < 9000 && (PED::IS_PED_RUNNING_MOBILE_PHONE_TASK(f, FALSE) || MOBILE::_IS_PED_MOBILE_PHONE_ACTIVE(f))) ++samples;
                             if (t < 11000) return Verdict::Running;
                             note = say("on the phone in %d looks", samples);
                             return samples > 10 ? Verdict::Pass : Verdict::Fail;
                         }});
        tests.push_back({"YOU, food: eat something from your bag", 92000,
                         [this](Ghost& g, uint32_t now, uint32_t t, std::string& note) {
                             const Entity me = game::activeLocalPed();
                             stand();
                             other->ped.pos = at(me) + Vec3{std::cos(heading) * 2.5f, std::sin(heading) * 2.5f, 0.f};
                             if (step == 0) step = 1, g.testSay("SELF TEST: take food in your hand and eat it slowly (an apple if you have one)");
                             Entity held = ENTITY::_GET_PED_RIGHT_HAND_ENTITY(me);
                             if (!there(held)) held = ENTITY::_GET_PED_LEFT_HAND_ENTITY(me);
                             const bool food = there(held) && ENTITY::IS_ENTITY_AN_OBJECT(held) &&
                                               held != WEAPON::GET_CURRENT_PED_WEAPON_ENTITY_INDEX(me, 0);
                             if (food && samples < 10 && (!stepAt || timeDiff(now, stepAt) >= 700)) {
                                 stepAt = now;
                                 ++samples;
                                 write("  your grip: %s", grip(me, held).c_str());
                             }
                             if (samples < 10 && !(samples && timeDiff(now, stepAt) > 5000) && t < 88000) return Verdict::Running;
                             note = say("measured %d times", samples);
                             return samples ? Verdict::Pass : Verdict::Skip;
                         }});
        tests.push_back({"YOU, star: press your enter-vehicle button at the car", 62000,
                         [this](Ghost& g, uint32_t now, uint32_t t, std::string& note) {
                             if (!carId || !there(car)) return note = "no car", Verdict::Skip;
                             ride();
                             const Entity me = game::activeLocalPed(), f = figure(g);
                             const Entity driver = VEHICLE::GET_PED_IN_VEHICLE_SEAT(car, -1);
                             if (step == 0) {
                                 if (game::seatOf(me, car) >= -1) return note = "you were in the car already", Verdict::Skip;
                                 if (driver != f && t < 6000) return Verdict::Running;
                                 step = 1;
                                 calmPolice(true);
                                 PLAYER::VI_RAISE_PLAYER_WANTED_LEVEL(me, 1);
                                 g.testSay("SELF TEST: go to the driver's door and press your ENTER VEHICLE button once");
                             }
                             const int seat = game::seatOf(me, car);
                             if (driver != f) ++samples;
                             if (step == 1 && seat >= -1) step = 2, stepAt = now;
                             const bool over = t > 58000;
                             if (!over && !(step == 2 && timeDiff(now, stepAt) > 3000)) return Verdict::Running;
                             PLAYER::CLEAR_PLAYER_WANTED_LEVEL(me);
                             calmPolice(false);
                             note = say("you in seat %d, partner at the wheel: %d, out of it in %d looks", seat, driver == f ? 1 : 0, samples);
                             if (over && step == 1 && samples == 0) return note += "; you did not get in", Verdict::Skip;
                             return seat >= 0 && driver == f && samples < 5 ? Verdict::Pass : Verdict::Fail;
                         }});
        static constexpr const char* kWheel[] = {"wheel1: he gets out, you may drive (never the exclusive driver)",
                                                 "wheel2: he gets out, you may drive (as in the mod)",
                                                 "wheel3: he gets out, you may drive (freed by naming you)"};
        for (int i = 1; i <= 3; ++i)
            tests.push_back({kWheel[i - 1], 40000, [this, i](Ghost& g, uint32_t now, uint32_t t, std::string& note) {
                                 const Entity me = game::activeLocalPed(), f = figure(g);
                                 if (!carId || !there(car)) return note = "no car", Verdict::Skip;
                                 const int seat = game::seatOf(me, car);
                                 const int driver = [&] {
                                     const Entity d = VEHICLE::GET_PED_IN_VEHICLE_SEAT(car, -1);
                                     return !d.valid() ? 0 : d == me ? 1 : d == f ? 2 : 3;
                                 }();
                                 game::VehicleController::wheelTrial = i == 1 ? 1 : i == 2 ? 0 : 2;
                                 if (step == 0) {  // both in, as after a ride
                                     ride();
                                     other->car = carId;
                                     if (seat != 0 && t < 2500) {
                                         TASK::CLEAR_PED_TASKS_IMMEDIATELY(me, FALSE, FALSE);
                                         PED::SET_PED_INTO_VEHICLE(me, car, 0);
                                     }
                                     if (t < 3500) return Verdict::Running;
                                     step = 1;
                                     stepAt = now;
                                     TASK::TASK_LEAVE_VEHICLE(me, car, 0, Entity{}, 0, 0);
                                 }
                                 stand(), other->car = 0;  // he is out of it
                                 if (step == 1) {
                                     if (PED::IS_PED_IN_ANY_VEHICLE(me, FALSE, FALSE, FALSE) || timeDiff(now, stepAt) < 4000) return Verdict::Running;
                                     step = 2;
                                     stepAt = now;
                                     samples = lowSamples = 0;
                                     TASK::TASK_ENTER_VEHICLE(me, car, 10000, -1, 2.f, 1);
                                 }
                                 // What happens when: who is at the wheel (0 nobody, 1 you, 2 he, 3 another), and what you do.
                                 const std::string is = say("wheel %d%s%s", driver, PED::IS_PED_GETTING_INTO_A_VEHICLE(me) ? " entering" : "",
                                                            PED::IS_PED_IN_ANY_VEHICLE(me, FALSE, FALSE, FALSE) ? " inside" : "");
                                 if (is != lastSeen) {
                                     lastSeen = is;
                                     if (trace.size() < 380) trace += say(" [%.1f s: %s]", timeDiff(now, stepAt) / 1000.f, is.c_str());
                                 }
                                 if (timeDiff(now, stepAt) < 13000) return Verdict::Running;
                                 other->car = carId;
                                 game::VehicleController::wheelTrial = 0;
                                 note = say("at the end wheel %d;", driver) + trace;
                                 return driver == 1 ? Verdict::Pass : Verdict::Fail;
                             }});
        (void)all;
    }

    // The partner at the wheel of the car.
    void ride() {
        stand();
        if (there(car)) other->ped.pos = at(car);
        other->ped.move = Move::Vehicle;
        other->ped.seat = 0;
        other->ped.vehicle = carId;
        other->ped.sharedVehicle = true;
    }

    void finish(Ghost& g) {
        write("DONE: %d passed, %d failed, %d skipped", passed, failed, skipped);
        const Entity me = game::activeLocalPed();
        if (there(car) && there(me) && PED::IS_PED_IN_ANY_VEHICLE(me, FALSE, FALSE, FALSE)) TASK::TASK_LEAVE_VEHICLE(me, car, 0, Entity{}, 0, 0);
        if (there(me)) PLAYER::CLEAR_PLAYER_WANTED_LEVEL(me);
        if (other) other->stop();
        other.reset();
        game::VehicleController::rideTrial = -1;
        game::VehicleController::wheelTrial = 0;
        game::Puppet::testPaused = false;
        calmPolice(false);
        g.leave();
        if (there(car)) {
            Entity gone = car;
            alignas(16) Entity ref = gone;
            ENTITY::SET_ENTITY_AS_NO_LONGER_NEEDED(reinterpret_cast<uint64_t>(&ref));
        }
        for (Entity* e : {&stranger, &bottle}) {
            if (there(*e)) game::deleteEntity(*e);
            *e = {};
        }
        car = {};
        carId = 0;
        active = false;
    }

    void tick(Ghost& g) {
        const uint32_t now = game::nowMs();
        if (!active) {
            if (lookAt && timeDiff(now, lookAt) < 2000) return;
            lookAt = now ? now : 1u;
            if (GetFileAttributesW(trigger.c_str()) == INVALID_FILE_ATTRIBUTES) return settleAt = 0, void();
            const Entity me = game::activeLocalPed();
            const bool alive = there(me) && !ENTITY::IS_ENTITY_DEAD(me);
            const bool riding = alive && PED::IS_PED_IN_ANY_VEHICLE(me, FALSE, FALSE, FALSE);
            const bool ready = alive && !riding && !g.inSession();
            // What holds it back, and what two less certain natives say, is written down: at first and every 30 s.
            if (!saidAt || timeDiff(now, saidAt) >= 30000) {
                saidAt = now ? now : 1u;
                write("found selftest.txt: figure %d, alive %d, in a vehicle %d, in a session %d (control %d, on foot %d)%s", there(me) ? 1 : 0,
                      alive ? 1 : 0, riding ? 1 : 0, g.inSession() ? 1 : 0,
                      PLAYER::IS_PLAYER_CONTROL_ON(game::activeLocalPlayerId()) ? 1 : 0, alive && PED::IS_PED_ON_FOOT(me) ? 1 : 0,
                      ready ? "; starts in 15 s" : "; waits");
            }
            if (!ready) return settleAt = 0, void();
            if (!settleAt) return settleAt = now ? now : 1u, void();
            if (timeDiff(now, settleAt) < 15000) return;  // the world around is loaded by then
            // The file may name the tests wanted, words with spaces between: joining always runs.
            std::string wanted;
            if (FILE* f = _wfsopen(trigger.c_str(), L"r", _SH_DENYNO)) {
                char b[256] = {};
                wanted.assign(b, std::fread(b, 1, sizeof(b) - 1, f));
                std::fclose(f);
            }
            DeleteFileW(trigger.c_str());
            active = true;
            saidAt = 0;
            begun = false;
            current = 0;
            passed = failed = skipped = 0;
            build(true);
            std::vector<std::string> words;
            for (size_t i = 0; i < wanted.size();) {
                const size_t from = wanted.find_first_not_of(" \r\n\t", i);
                if (from == std::string::npos) break;
                const size_t to = std::min(wanted.find_first_of(" \r\n\t", from), wanted.size());
                words.push_back(wanted.substr(from, to - from));
                i = to;
            }
            if (!words.empty())
                std::erase_if(tests, [&](const Test& t) {
                    const std::string name = std::string(t.name).substr(0, std::string(t.name).find(':'));
                    return name != "join" && std::none_of(words.begin(), words.end(), [&](const std::string& w) { return (' ' + name + ' ').find(' ' + w + ' ') != std::string::npos; });
                });
            write("START: %zu tests, LuzLink of %s %s", tests.size(), __DATE__, __TIME__);
        }
        if (other) other->tick(now);
        if (current >= tests.size()) return finish(g);
        Test& test = tests[current];
        if (!begun) {
            begun = true;
            startedAt = now;
            step = samples = lowSamples = unknown = 0;
            heDrags = heDragged = meDragged = 0;
            trace.clear();
            lastSeen.clear();
            stepAt = 0;
            low = restHand = biteHand = 9.f;
            write("begin %s", test.name);
        }
        const uint32_t t = static_cast<uint32_t>(timeDiff(now, startedAt));
        std::string note;
        Verdict v = Verdict::Fail;
        if (current > 0 && (!other || !other->connected())) note = "the connection is gone";
        else v = test.step(g, now, t, note);
        if (v == Verdict::Running) {
            if (t < test.limitMs) return;
            v = Verdict::Fail;
            note = note.empty() ? "not done in time" : note;
        }
        (v == Verdict::Pass ? passed : v == Verdict::Skip ? skipped : failed)++;
        write("%s %s: %s", v == Verdict::Pass ? "PASS" : v == Verdict::Skip ? "SKIP" : "FAIL", test.name, note.c_str());
        begun = false;
        if (current == 0 && v != Verdict::Pass) return finish(g);
        ++current;
    }
};

SelfTest::SelfTest(const std::wstring& home) : p_(std::make_unique<Impl>()) {
    p_->dev = home + L"\\dev";
    p_->trigger = p_->dev + L"\\selftest.txt";
    p_->log = p_->dev + L"\\SelfTest.log";
}
SelfTest::~SelfTest() = default;
bool SelfTest::running() const { return p_->active; }
void SelfTest::tick(Ghost& ghost) { p_->tick(ghost); }

}  // namespace luzlink
