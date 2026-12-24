// S4.2 & S4.3 plugin adapter (script fiber only): passenger boarding redirect, seat reservation, drive-by gating,
// empty-driver ownership takeover and cooperative driver<->passenger seat swap.
#pragma once
#include <cstdint>
#include <functional>
#include <string>

#include "luzlink/link.h"
#include "luzlink/state.h"
#include "luzlink/vehicles.h"
#include "shared.h"

namespace luzlink::game {

class VehicleController {
public:
    static inline int wheelTrial = 0;  // self-test: 1 no exclusive driver at all, 2 the wheel is freed by naming this player
    static inline int rideTrial = -1;  // self-test: which way of keeping a passenger seated is tried, -1 none
    using NotifyFn = std::function<void(const std::string& text, bool popup, int tone)>;

    struct Info {
        VehicleConfig config;
        VehicleStats stats;
        bool inSharedCar = false;
        bool sameVehicle = false;
        bool canSwapDriver = false;
        NetId sharedVehId = 0;
        int8_t localSeat = kSeatNone;
        int8_t peerSeat = kSeatNone;
        SwapPhase swapPhase = SwapPhase::Idle;
        bool swapBecomingDriver = false;
    };

    void load(const std::wstring& iniPath);
    void reset(uint32_t now);

    const VehicleConfig& config() const { return cfg_; }
    void setPassengerRedirect(bool on, const std::wstring& iniPath);
    void setAutoTakeover(bool on, const std::wstring& iniPath);
    void setAutoAcceptSwap(bool on, const std::wstring& iniPath);
    void setDrivebySync(bool on, const std::wstring& iniPath);
    void setProbe(bool on, const std::wstring& iniPath);

    // Trigger cooperative driver<->passenger swap (or accept an incoming ask) from F4 UI.
    bool triggerDriverSwap(uint32_t now);
    void recordDrivebyShots(uint32_t count);

    void onRadio(const RadioEvent& e, uint32_t now) {
        if (radio_.receive(e, now)) ++radioReceived_;
    }
    void onEvent(const VehicleActionEvent& ev, const SharedWorld& shared, const PedState* peer, Entity puppet,
                 uint32_t now);
    void figurePulled(uint32_t at, Entity from) { pulledAt_ = at, pulledFrom_ = from; }
    void tick(Link& link, SharedWorld& shared, uint32_t now, const PedState* peer, Entity puppet, bool suspended,
              const NotifyFn& notify = {});

    Info info() const { return info_; }

private:
    VehicleSnapshot buildSnapshot(NetId netId, const SharedWorld& shared, const PedState* peer, Entity puppet) const;
    static int8_t peerSeatIn(NetId vehId, Entity vehEntity, const PedState* peer, Entity puppet);

    void clearRadio();
    RadioSync radio_{};
    Entity radioCar_{};
    uint8_t appliedStation_ = 255;
    uint32_t radioSent_ = 0, radioReceived_ = 0, radioApplied_ = 0, attempted_ = 0;
    VehicleConfig cfg_{};
    VehicleSync sync_{};
    Info info_{};

    Boarding redirected_;
    bool granted_ = false;
    Entity seatCar_{};  // the partner drives it: this player goes into a passenger seat, now
    uint32_t seatFrom_ = 0;
    int seatTries_ = 0;
    // This player as the partner's passenger: car, seat, when last so, and how often the game reached for the wheel.
    Entity rideCar_{};
    Entity soleCar_{};       // the car only the partner's figure may drive, as this player sits beside it
    uint32_t soleAt_ = 0, soleSeen_ = 0;
    void soleDriver(Entity car, Entity driver, uint32_t now);
    void freeWheel();
    int rideSeat_ = -2;
    uint32_t rideAt_ = 0, rideBackAt_ = 0;
    int rideBacks_ = 0;
    uint32_t pulledAt_ = 0;
    Entity pulledFrom_{};
    int boardAim_ = -99, boardLogs_ = 0;
    bool boardNamed_ = false;
    const char* seatWhy_ = "";
    NetId redirectVeh_ = 0;
    int8_t redirectSeat_ = kSeatNone;
    uint32_t lastRedirectAt_ = 0;
    uint32_t lastFullToastAt_ = 0;

    NetId lastRemoteVeh_ = 0;
    int8_t lastRemoteSeat_ = kSeatNone;

    NetId swapExecVeh_ = 0;
    bool swapExecBecomeDriver_ = false;
    int8_t swapExecTargetSeat_ = kSeatNone;
    uint32_t swapExecAt_ = 0;
    bool swapSeatApplied_ = false;
    uint32_t contestedAt_ = 0;  // since when both sit at the wheel
};

}  // namespace luzlink::game
