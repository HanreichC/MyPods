// MyPods
// License: GPL-3.0

#pragma once
#include "AapCapability.h"
#include <atomic>
#include <condition_variable>
#include <thread>
#include <chrono>
#include <map>
#include <mutex>
#include <optional>

namespace MyPods
{
    // Apple's "Connect to This Mac: Automatically": the AirPods follow whichever device starts playing.
    // The AirPods relay "smart routing" messages between their sources (AAP opcode 0x10 out, 0x11 in),
    // report who streams (0x0E) and who is connected (0x2E); control command 0x06 = "owns connection".
    // Packet layouts from LibrePods (docs/opcodes.md, AACPManager.kt). The iPhone only talks to this
    // computer if BlueZ announces an Apple DeviceID (see README).
    class AapAudioSwitchCapability : public AapCapability
    {
    private:
        std::atomic<int> mode{0}; // 0 = automatically, 1 = when last connected to this computer
        std::string localMac;
        std::string otherDevice; // "iPhone", "iPad", "Mac" … whoever took the audio
        std::string lastA2dp;
        std::vector<std::string> connectedDevices;
        std::vector<std::string> talkingDevices; // sent us their audio source or smart routing: connected to the AirPods
        void Talking(const std::string &mac);
        std::mutex stateLock;
        std::atomic<int> sourceType{0}; // 0 none, 1 call, 2 media (from 0x0E)
        std::atomic<bool> busy{false};
        std::atomic<bool> released{false};
        std::atomic<bool> cardSeen{false}; // their PipeWire card since they connected
        std::atomic<int64_t> bleInEarAt{0};
        std::atomic<int64_t> bleInCaseAt{0};
        std::atomic<bool> routeWhenWorn{false}; // connected in the case: their audio stayed off until they're worn
        std::atomic<bool> claimed{false};       // "owns connection" sent on this connection
        std::atomic<int> ownsReport{-1};        // the AirPods' last "owns connection" since the claim: 1, 0, -1 = none
        std::atomic<bool> reclaimed{false};     // claimed once more after an "owns connection 0" in the grace
        std::atomic<int64_t> takeoverAt{0};
        size_t playbackEventId{};
        size_t leEventId{};
        size_t cardEventId{};

        // Nothing out of the speakers while the AirPods are worn and another device has them: the default output is
        // a silent one (AudioEffects::HoldSink) until they play this computer, are taken out, or the user picks an
        // output. A worker looks every second and when woken; it alone touches holding and heldOutput.
        std::thread holdWorker;
        std::mutex holdLock;
        std::condition_variable holdWake;
        bool holdExit = false;
        bool holdKick = false;
        bool holding = false;
        std::string heldOutput;               // the output to give back
        std::atomic<bool> holdBlocked{false}; // the user picked an output or a takeover failed: not again until taken out
        void HoldWorker();
        void UpdateHold();
        void WakeHold();

        bool InEar();
        bool InCase();
        void TakeOver(bool manual);
        // "owns connection" and the hijack to every other device on the AirPods; returns how many were asked
        size_t Claim();
        void Release(bool answerRequest);

    protected:
        nlohmann::json CreateJsonBody() override;
        void OnReceivedData(const std::vector<unsigned char> &data) override;
        void Reset() override;

    public:
        // R13: playback that starts without a media player (games), read off the applications' streams. An application
        // starts once it has played for 3 s, so a chime doesn't count, and again only after 5 s without a stream: a game
        // that reopens its output because the iPhone took the AirPods doesn't pull them back.
        // ponytail: an open stream counts as playing even while it's silent; measuring its level would tell
        struct StreamStarts
        {
            struct App { int64_t since, seen; bool started; };
            std::map<std::string, App> apps;
            bool first = true; // what already plays at the first look didn't start now
            std::optional<std::string> Update(const std::vector<StreamInfo> &streams, int64_t now);
        };

        explicit AapAudioSwitchCapability(AapDevice &device);
        ~AapAudioSwitchCapability() override;
        void SetFromJson(const nlohmann::json &json) override;

        static std::vector<unsigned char> OwnsConnection(bool owns);
        static std::vector<unsigned char> SmartRouting(const std::string &targetMac, const std::vector<unsigned char> &body);
        // The name the iPhone shows in its "moved to" banner: at most 32 bytes (one OPACK short string),
        // cut on a UTF-8 character boundary; "Linux" if there is none
        static std::string BannerName(const std::string &name);
        static std::vector<unsigned char> MediaInformation(const std::string &targetMac, const std::string &selfMac, const std::string &selfName);
        // To a device that newly connected to the AirPods (0x2E): who this computer is and that it's a multipoint
        // ("TiPi") peer. Without them a device that connects after this computer never learns of it and holds back:
        // the iPhone then needs the AirPods picked by hand instead of taking them back on its own.
        static std::vector<unsigned char> NewDeviceInformation(const std::string &targetMac, const std::string &selfMac, const std::string &selfName);
        static std::vector<unsigned char> AddTiPiDevice(const std::string &targetMac, const std::string &selfMac, const std::string &selfName);
        // The adapter's name, as the iPhone shows it ("Moved to ...")
        static std::string LocalName();
        static std::vector<unsigned char> ShowNearbyUI(const std::string &targetMac);
        static std::vector<unsigned char> HijackRequest(const std::string &targetMac);
        static std::optional<std::pair<std::string, int>> ParseAudioSource(const std::vector<unsigned char> &data);
        static std::vector<std::string> ParseConnectedDevices(const std::vector<unsigned char> &data);
    };
}
