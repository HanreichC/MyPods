// MyPods
// License: GPL-3.0

#include "TestsCore.h"
#include "BlockingQueue.h"
#include "client/Client.h"
#include "settings/SettingsService.h"
#include "device/capabilities/aap/AapDeviceInfoCapability.h"
#include "StringUtils.h"
#include "Logger.h"
#include "DevicesInfoFetcher.h"
#include "device/AapDevice.h"
#include "device/BhfDevice.h"
#include "device/capabilities/cmn/CmnAudioEffectsCapabilities.h"
#include "dbus/BatteryProvider.h"
#include "device/capabilities/aap/AapControlCapability.h"
#include "device/capabilities/aap/AapAudioSwitchCapability.h"
#include "device/capabilities/aap/AapAttCapabilities.h"
#include "device/capabilities/aap/AapConversationAwarenessStateCapability.h"
#include "sdk/aap/Att.h"
#include "media/EarDetectionPause.h"
#include "sdk/aap/watchers/AapAncWatcher.h"
#include "device/BeoplayE8.h"

#include <atomic>
#include <map>
#include <thread>
#include <cmath>

#include <filesystem>
#include <fstream>

using namespace MyPods;

#ifndef _WIN32
namespace
{
    // records where the control channel gets stopped
    struct StopProbe : Device
    {
        std::atomic<bool> stopped{false};
        std::thread::id stoppedOn{};
        StopProbe(std::shared_ptr<DBusDeviceInfo> info, std::shared_ptr<SettingsService> settings) : Device(info, nullptr, settings)
        {
            _client = Client::CreateRFCOMM("00:00:00:00:00:00", ""); // empty UUID: fails at once, no Bluetooth
            Init();
        }
        ~StopProbe() override { Shutdown(); }
        void OnResponseDataReceived(const std::vector<unsigned char> &) override {}
        void OnClientStopped() override
        {
            if (!stopped)
                stoppedOn = std::this_thread::get_id();
            stopped = true;
        }
    };
}
#endif

TestsCore::TestsCore()
{
    // Beoplay E8: the state notifications as captured on the earbuds (docs/beoplay-e8.md)
    {
        using BeoplayE8::Transparency;
        Test("Beoplay E8: normal", Transparency({0x03, 0x00, 0x02}) == false);
        Test("Beoplay E8: transparency", Transparency({0x03, 0x00, 0x03}) == true);
        Test("Beoplay E8: paused, transparency", Transparency({0x03, 0x01, 0x03}) == true);
        Test("Beoplay E8: unknown mode and short packet ignored", !Transparency({0x03, 0x00, 0x05}) && !Transparency({0x03, 0x00}));
        Test("Beoplay E8: only the 1st gen by name", BeoplayE8::Is("Beoplay E8") && !BeoplayE8::Is("Beoplay E8 2.0"));
    }

    // send queue: Close wakes the writer, Reopen drops what a previous session left behind
    {
        BlockingQueue<int> queue;
        queue.Put(1);
        queue.Close();
        bool closed = !queue.Take().has_value();
        queue.Reopen();
        queue.Put(2);
        Test("Queue close wakes Take, reopen drops stale items", closed && queue.Take() == 2);
    }

    // a channel that can't be opened must report it, not end the daemon (it used to call exit)
    {
        auto client = Client::CreateRFCOMM("00:00:00:00:00:00", ""); // empty UUID: fails without touching Bluetooth
        bool started = client->Start();
        client->Stop();
        Test("Client start failure returns false", !started && !client->IsStarted());
    }

    // settings: a damaged file is kept aside instead of stopping the daemon, writes survive a restart
    {
        auto dir = std::filesystem::temp_directory_path() / "mypods-selftest";
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        auto path = (dir / "config.toml").string();
        std::ofstream(path) << "this is = = not toml [";

        bool survived = true;
        try
        {
            SettingsService settings{path};
            settings.SaveSetting("AA_BB", "irk", std::string{"00112233"});
        }
        catch (const std::exception &)
        {
            survived = false;
        }
        Test("Settings survive a damaged file", survived && std::filesystem::exists(path + ".broken"));

        SettingsService reloaded{path};
        auto irk = reloaded.GetValue<std::string>("AA_BB", "irk");
        Test("Settings persist, no temp file left", irk == "00112233" && !std::filesystem::exists(path + ".tmp"));

        // from when MyPods was called MagicPods: its own table moves to the new name, the headphones' stay
        auto oldPath = (dir / "old.toml").string();
        std::ofstream(oldPath) << "[magicpods]\nhiRes = true\n[AA_BB]\nirk = \"00\"\n";
        SettingsService migrated{oldPath};
        Test("Settings: [magicpods] becomes [mypods]", migrated.GetValue<bool>("mypods", "hiRes") == true &&
             migrated.GetSettings("magicpods").empty() && migrated.GetValue<std::string>("AA_BB", "irk") == "00");
#ifndef _WIN32
        auto perms = std::filesystem::status(path).permissions();
        Test("Settings file private (0600)", perms == (std::filesystem::perms::owner_read | std::filesystem::perms::owner_write));
#endif

        // a file that can't be written (here: its directory is a file) is logged, not thrown: writes
        // come from the AAP reader and D-Bus threads, where an exception ends the daemon
        bool unwritableSurvived = true;
        try
        {
            SettingsService unwritable{path + "/config.toml"};
            unwritable.SaveSetting("AA_BB", "enc", std::string{"44"});
            unwritableSurvived = unwritable.GetValue<std::string>("AA_BB", "enc") == "44";
        }
        catch (const std::exception &)
        {
            unwritableSurvived = false;
        }
        Test("Settings write failure keeps the daemon running", unwritableSurvived);
        Test("Settings typed read of a missing or other-typed value", !reloaded.GetValue<int64_t>("AA_BB", "irk") &&
                                                                          !reloaded.GetValue<bool>("nope", "irk"));
        std::filesystem::remove_all(dir);
    }

    // BLE scan: only for AirPods; on Linux paused while they are connected (AAP has everything, the inquiry can
    // make A2DP stutter), kept for automatic switching even with the popup off; on Windows the ads are all there is
    Test("BLE scan off without AirPods", !DevicesInfoFetcher::ShouldScan(true, true, false, false, true));
    Test("BLE scan for the popup", DevicesInfoFetcher::ShouldScan(true, true, true, false, false));
    Test("BLE scan paused while connected (Linux)", !DevicesInfoFetcher::ShouldScan(true, true, true, true, true));
    Test("BLE scan for switching with the popup off", DevicesInfoFetcher::ShouldScan(false, true, true, false, true));
    Test("BLE scan off when neither needs it", !DevicesInfoFetcher::ShouldScan(false, true, true, false, false));
    Test("BLE scan while connected (Windows)", DevicesInfoFetcher::ShouldScan(false, false, true, true, false));

    // Control commands (LibrePods docs/control_commands.md)
    Test("Control packet: allow Off", AapControlCapability::Packet(0x34, 0x01) == StringUtils::HexStringToBytes("0400040009003401000000"));
    Test("Control packet: hearing aid on", AapControlCapability::Packet(0x2C, 0x01, 0x01) == StringUtils::HexStringToBytes("0400040009002C01010000"));
    Test("Listening modes need two", !AapControlCapability::IsValidListeningModes(AapControlCapability::MODE_ANC) &&
                                         AapControlCapability::IsValidListeningModes(AapControlCapability::MODE_ANC | AapControlCapability::MODE_TRANSPARENCY) &&
                                         !AapControlCapability::IsValidListeningModes(0) && !AapControlCapability::IsValidListeningModes(0x10 | 0x03));

    // Conversation Awareness levels: 1/2 lower the volume, 6/8/9 bring it back
    Test("CA level to speaking", AapConversationAwarenessStateCapability::SpeakingFromLevel(1) == true &&
                                     AapConversationAwarenessStateCapability::SpeakingFromLevel(2) == true &&
                                     AapConversationAwarenessStateCapability::SpeakingFromLevel(9) == false &&
                                     !AapConversationAwarenessStateCapability::SpeakingFromLevel(4).has_value());

    // Battery for BlueZ: the emptier bud, the case and stale readings don't count
    Test("Battery level for the system", BatteryProvider::Level({{DeviceBatteryType::Left, DeviceBatteryStatus::Connected, 80, false},
                                                                  {DeviceBatteryType::Right, DeviceBatteryStatus::Connected, 60, false},
                                                                  {DeviceBatteryType::Case, DeviceBatteryStatus::Connected, 5, false}}) == 60 &&
                                             BatteryProvider::Level({{DeviceBatteryType::Left, DeviceBatteryStatus::Cached, 40, false}}) == std::nullopt);

    // ATT: request PDUs and the transparency characteristic (LibrePods Transparency.kt layout)
    {
        Test("ATT read/write PDUs", Att::Read(Att::LOUD_SOUND_REDUCTION) == std::vector<uint8_t>{0x0A, 0x1B, 0x00} &&
                                        Att::Write(Att::LOUD_SOUND_REDUCTION, {0x01}) == std::vector<uint8_t>{0x12, 0x1B, 0x00, 0x01});
        Att::TransparencySettings settings;
        settings.enabled = true;
        settings.left.eq[3] = 42.5f;
        settings.left.amplification = 0.25f;
        settings.right.amplification = 0.75f;
        settings.ownVoice = 0.5f;
        auto bytes = settings.Encode();
        auto parsed = Att::TransparencySettings::Parse(bytes);
        Test("Transparency encode/parse", bytes.size() == 104 && parsed && parsed->enabled && parsed->left.eq[3] == 42.5f &&
                                              parsed->right.amplification == 0.75f && parsed->ownVoice == 0.5f &&
                                              bytes[0] == 0x00 && bytes[3] == 0x3F); // 1.0f little endian: 00 00 80 3F
        auto json = AapTransparencyCapability::ToJson(*parsed);
        Test("Transparency amplification and balance", std::abs(json["amplification"].get<float>() - 0.5f) < 1e-6 &&
                                                           std::abs(json["balance"].get<float>() - 0.5f) < 1e-6);
        AapTransparencyCapability::Apply(*parsed, {{"balance", 0.0}, {"tone", 0.3}});
        Test("Transparency apply keeps the rest", parsed->left.amplification == 0.5f && parsed->right.amplification == 0.5f &&
                                                      std::abs(parsed->left.tone - 0.3f) < 1e-6 && parsed->left.eq[3] == 42.5f);
        Test("Transparency too short", !Att::TransparencySettings::Parse(std::vector<uint8_t>(60)).has_value());

        // one ATT request at a time; answers name the handle read; an unanswered request is dropped after 2 s
        Att::RequestQueue queue;
        auto t0 = Att::RequestQueue::Clock::now();
        auto first = queue.Push(Att::Read(Att::LOUD_SOUND_REDUCTION), Att::LOUD_SOUND_REDUCTION, t0);
        auto second = queue.Push(Att::Read(Att::TRANSPARENCY), Att::TRANSPARENCY, t0);
        auto [answered, next] = queue.Answered(t0);
        Test("ATT queue: one request in flight", first == Att::Read(Att::LOUD_SOUND_REDUCTION) && !second &&
                                                     answered == Att::LOUD_SOUND_REDUCTION && next == Att::Read(Att::TRANSPARENCY));
        auto stuck = queue.Push(Att::Write(Att::LOUD_SOUND_REDUCTION, {0x01}), 0, t0 + std::chrono::seconds(3));
        Test("ATT queue: unanswered request given up", stuck == Att::Write(Att::LOUD_SOUND_REDUCTION, {0x01}) &&
                                                           queue.Answered(t0).first == 0);
    }

    // Ear detection: pause when a bud comes out, resume once as many are back as before
    Test("Ear pause: first reading does nothing", EarDetectionPause::Decide(-1, 1, false, 0) == 0);
    Test("Ear pause: bud out pauses", EarDetectionPause::Decide(2, 1, false, 0) == -1);
    Test("Ear pause: second bud out keeps it paused", EarDetectionPause::Decide(1, 0, true, 2) == 0);
    Test("Ear pause: one back of two waits", EarDetectionPause::Decide(0, 1, true, 2) == 0);
    Test("Ear pause: both back resumes", EarDetectionPause::Decide(1, 2, true, 2) == 1);
    Test("Ear pause: out without playback, nothing to resume", EarDetectionPause::Decide(1, 2, false, 2) == 0);

    // AirPods Pro information packet as captured by LibrePods (docs/AAP Definitions.md)
    {
        auto packet = StringUtils::HexStringToBytes(
            "040004001d0002d5000400416972506f64732050726f004133303438004170706c6520496e632e0051584e524848595850360036312e"
            "313836383034303030323030303030302e323731330036312e313836383034303030323030303030302e3237313300312e302e3000");
        auto info = AapDeviceInfoCapability::Parse(packet);
        Test("AAP device info parsed", info && info->name == "AirPods Pro" && info->model == "A3048" &&
                                           info->manufacturer == "Apple Inc." && info->serial == "QXNRHHYXP6" &&
                                           info->firmware == "61.1868040002000000.2713");
        packet.resize(40); // cut off inside the strings
        Test("AAP device info cut off is ignored", !AapDeviceInfoCapability::Parse(packet));

        Test("AAP rename packet", AapDeviceInfoCapability::RenamePacket("Pods") ==
                                      std::vector<unsigned char>{0x04, 0x00, 0x04, 0x00, 0x1A, 0x00, 0x01, 0x04, 0x00, 'P', 'o', 'd', 's'});
        Test("AAP rename rejects bad names", AapDeviceInfoCapability::RenamePacket("").empty() &&
                                                 AapDeviceInfoCapability::RenamePacket(std::string(33, 'x')).empty() &&
                                                 AapDeviceInfoCapability::RenamePacket("a\nb").empty());
    }

    // setters range-check before narrowing to a byte: 257 must not become 1 (ANC Off)
    Test("Selected byte in range", Capability::SelectedByte({{"selected", 0}}) == 0 && Capability::SelectedByte({{"selected", 255}}) == 255);
    Test("Selected byte rejects out of range and non-integers",
         !Capability::SelectedByte({{"selected", 257}}) && !Capability::SelectedByte({{"selected", -1}}) &&
             !Capability::SelectedByte({{"selected", 4294967297LL}}) && !Capability::SelectedByte({{"selected", "1"}}) &&
             !Capability::SelectedByte(nlohmann::json::object()));

    // an ANC byte outside 1..4 is ignored, not shown as Off
    {
        AapAncWatcher watcher;
        bool fired = false;
        watcher.GetEvent().Subscribe([&](size_t, AapAncMode) { fired = true; });
        watcher.ProcessResponse({0x04, 0x00, 0x04, 0x00, 0x09, 0x00, 0x0d, 0x07, 0x00, 0x00, 0x00});
        Test("ANC unknown mode ignored", !fired);
    }

    // Events: once Unsubscribe returns, a call on another thread has finished and none follows, so an owner
    // unsubscribing in its destructor is never called afterwards (before, a firing thread's snapshot could)
    {
        Event<int> event;
        std::atomic<bool> stop{false};
        std::atomic<int> lateCalls{0};
        std::thread firing([&]() { while (!stop) event.FireEvent(1); });
        // one flag per owner, kept: "gone" stays visible to a call that comes too late
        std::vector<std::atomic<bool>> gone(500);
        for (auto &owner : gone)
        {
            auto id = event.Subscribe([&owner, &lateCalls](size_t, const int &) {
                std::this_thread::sleep_for(std::chrono::microseconds(200)); // still inside when the owner goes
                if (owner)
                    lateCalls++;
            });
            std::this_thread::sleep_for(std::chrono::microseconds(100));
            event.Unsubscribe(id);
            owner = true; // the owner's destructor has run
        }
        stop = true;
        firing.join();
        int calls = 0;
        event.Subscribe([&](size_t id, const int &) { calls++; event.Unsubscribe(id); });
        event.FireEvent(1);
        event.FireEvent(1);
        Test("Events: no call after Unsubscribe, a listener may unsubscribe itself", lateCalls == 0 && calls == 1);
    }

    // Signal path: why what plays isn't bit-perfect, from the streams and the output
    {
        using Path = CmnSignalPathCapability;
        SinkDetails dac{96000, "s32le", 2, "", 7}, aac{48000, "s16le", 2, "aac", 8};
        StreamInfo flac96{7, 96000, "s24le", 2, 1.0, false}, browser{7, 48000, "float32le", 2, 1.0, false};
        auto reasons = [](const nlohmann::json &path) { return path["reasons"].get<std::vector<std::string>>(); };
        auto perfect = Path::Describe({flac96}, dac, false);
        Test("Signal path: 96/24 into a 96/32 DAC is bit-perfect", perfect["bitPerfect"] == true && reasons(perfect).empty() &&
                                                                    perfect["source"]["rate"] == 96000 && perfect["source"]["bits"] == 24);
        auto quiet = flac96;
        quiet.volume = 0.5;
        Test("Signal path: resampled, reduced, volume, chain, Bluetooth",
             reasons(Path::Describe({flac96}, aac, false)) == std::vector<std::string>{"encoded", "resampled", "reduced"} &&
             reasons(Path::Describe({quiet}, dac, true)) == std::vector<std::string>{"processed", "volume"} &&
             reasons(Path::Describe({browser}, SinkDetails{48000, "s24le", 2, "", 7}, false)).empty());
        auto both = Path::Describe({browser, flac96}, dac, false);
        Test("Signal path: the richest stream is the source, nothing playing is not bit-perfect",
             both["source"]["rate"] == 96000 && reasons(both) == std::vector<std::string>{"resampled"} &&
             Path::Describe({}, dac, false)["bitPerfect"] == false && Path::Describe({}, dac, false)["playing"] == false);
        Test("Signal path: bits of a format", Path::Bits("s16le") == 16 && Path::Bits("s24-32le") == 24 && Path::Bits("float32le") == 32 &&
                                              Path::Bits("u8") == 8 && Path::Bits("alaw") == 0);
        auto rule = AudioEffects::BluetoothQualityConfig({"bluez_card.AA_BB_CC_DD_EE_FF", "bluez_card.11_22_33_44_55_66"});
        Test("Bluetooth quality: one WirePlumber rule for the chosen headphones, none without",
             rule.find("{ device.name = \"bluez_card.AA_BB_CC_DD_EE_FF\" }") != std::string::npos &&
             rule.find("bluez_card.11_22_33_44_55_66") != std::string::npos && rule.find("bluez5.a2dp.aac.bitratemode = 5") != std::string::npos &&
             rule.find("bluez5.a2dp.ldac.quality = \"hq\"") != std::string::npos && AudioEffects::BluetoothQualityConfig({}).empty());
    }

    // R13: playback that starts without a media player, second by second
    {
        AapAudioSwitchCapability::StreamStarts starts;
        int64_t now = 100000;
        auto play = [&](std::vector<std::string> apps, int seconds, bool paused = false)
        {
            std::vector<StreamInfo> streams;
            for (auto &app : apps)
                streams.push_back({7, 48000, "float32le", 2, 1.0, paused, app});
            std::string started;
            for (int i = 0; i < seconds; i++, now += 1000)
                started += starts.Update(streams, now).value_or("");
            return started;
        };
        Test("Stream starts: already playing at the first look is no start", play({"radio"}, 10).empty());
        Test("Stream starts: a game does, once", play({"radio", "game"}, 20) == "game");
        Test("Stream starts: its stream reopened within 5 s is the same playback", play({"radio"}, 3).empty() && play({"radio", "game"}, 10).empty());
        Test("Stream starts: again after a longer silence", play({"game"}, 8, true).empty() && play({"game"}, 5) == "game");
        Test("Stream starts: chimes, system sounds and filters don't", play({"chat"}, 2).empty() && play({}, 1).empty() && play({"chat"}, 2).empty() &&
                                                                      play({""}, 10).empty());
    }

    // log lines longer than the old 512 byte buffer: whole, not read past the buffer
    {
        std::string longLine(2000, 'x');
        Test("Log line over 512 bytes kept whole", StringUtils::Format("%s!", longLine.c_str()) == longLine + "!");
    }

    // sinks by name: a bluez part names its sink, one monitor's output never another's
    {
        Test("Sink names: bluez part names its sink", PulseAudioClient::SinkOf("bluez_output.AA_BB_CC_DD_EE_FF.1", "bluez_output.AA_BB_CC_DD_EE_FF") &&
                                                      PulseAudioClient::SinkOf("alsa_output.pci.hdmi-stereo", "alsa_output.pci.hdmi-stereo"));
        Test("Sink names: hdmi-stereo is not hdmi-stereo-extra1", !PulseAudioClient::SinkOf("alsa_output.pci.hdmi-stereo-extra1", "alsa_output.pci.hdmi-stereo") &&
                                                                  !PulseAudioClient::SinkOf("bluez_output.AA_BB_CC_DD_EE_FF0.1", "bluez_output.AA_BB_CC_DD_EE_FF"));
    }

#ifndef _WIN32
    // BlueZ reports the disconnect on the D-Bus thread; stopping there waited for a Start() still connecting
    try
    {
        std::map<std::string, std::map<std::string, sdbus::Variant>> interfaces{{"org.bluez.Device1", {
            {"Address", sdbus::Variant{std::string("00:00:00:00:00:01")}},
            {"Connected", sdbus::Variant{true}},
        }}};
        auto info = std::make_shared<DBusDeviceInfo>(sdbus::ObjectPath{"/org/bluez/hci0/dev_00_00_00_00_00_01"}, interfaces);
        auto path = std::filesystem::temp_directory_path() / "mypods-selftest-stop.toml";
        StopProbe probe{info, std::make_shared<SettingsService>(path.string())};
        info->GetConnectionStatus().SetValue(false); // what PropertiesChanged does
        for (int i = 0; i < 200 && !probe.stopped; i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        Test("Disconnect stops the channel off the D-Bus thread", probe.stopped && probe.stoppedOn != std::this_thread::get_id());
        std::filesystem::remove(path);
    }
    catch (const sdbus::Error &e)
    {
        Logger::Info("Disconnect stop check skipped, no system bus: %s", e.getMessage().c_str());
    }

    // wired headphones: which sinks count, and what they are called
    {
        pa_sink_port_info headphones{}, speaker{};
        headphones.name = "analog-output-headphones";
        headphones.description = "Kopfhörer";
        headphones.type = PA_DEVICE_PORT_TYPE_HEADPHONES;
        headphones.available = PA_PORT_AVAILABLE_YES;
        speaker.name = "analog-output-speaker";
        speaker.type = PA_DEVICE_PORT_TYPE_SPEAKER;
        auto sink = [](const char *name, const char *description, pa_sink_port_info *port, std::map<std::string, std::string> props) {
            auto info = std::make_shared<pa_sink_info>();
            info->name = name;
            info->description = description;
            info->active_port = port;
            info->proplist = pa_proplist_new();
            for (auto &[k, v] : props)
                pa_proplist_sets(info->proplist, k.c_str(), v.c_str());
            auto output = PulseAudioClient::WiredHeadphones(*info);
            pa_proplist_free(info->proplist);
            return output;
        };
        std::map<std::string, std::string> alsa{{"device.api", "alsa"}, {"device.bus", "pci"}};
        auto jack = sink("alsa_output.pci.analog-stereo", "Built-in Audio", &headphones, alsa);
        bool speakers = !sink("alsa_output.pci.analog-stereo", "Built-in Audio", &speaker, alsa);
        headphones.available = PA_PORT_AVAILABLE_NO;
        bool empty = !sink("alsa_output.pci.analog-stereo", "Built-in Audio", &headphones, alsa);
        auto headset = sink("alsa_output.usb-Sennheiser.analog-stereo", "Sennheiser Headset Analog Stereo", nullptr,
                            {{"device.api", "alsa"}, {"device.bus", "usb"}, {"device.product.name", "Sennheiser Headset"}});
        bool usbSpeaker = !sink("alsa_output.usb-Speaker.analog-stereo", "USB Speaker", nullptr, {{"device.api", "alsa"}, {"device.bus", "usb"}});
        bool bluetooth = !sink("bluez_output.AA_BB.1", "AirPods", nullptr, {{"device.api", "bluez5"}, {"device.form_factor", "headset"}});
        bool chain = !sink(AudioEffects::SINK_NAME, "MyPods", nullptr, {});
        Test("Wired headphones: jack plugged, by its port's name", jack && jack->name == "Kopfhörer" && !jack->usb);
        Test("Wired headphones: speakers, empty jack, USB speaker", speakers && empty && usbSpeaker);
        Test("Wired headphones: USB headset by product name", headset && headset->usb && headset->name == "Sennheiser Headset");
        Test("Wired headphones: not Bluetooth, not the effect chain", bluetooth && chain);
    }

    // a laptop's one card with speakers and HDMI: only the active profile has a sink, the other output is offered by profile
    {
        auto profile = [](const char *name, uint32_t priority, int available, uint32_t sinks) {
            pa_card_profile_info2 p{};
            p.name = name;
            p.priority = priority;
            p.available = available;
            p.n_sinks = sinks;
            return p;
        };
        auto analog = profile("output:analog-stereo+input:analog-stereo", 6565, 1, 1);
        auto hdmi = profile("output:hdmi-stereo+input:analog-stereo", 5965, 1, 1);
        auto hdmiOnly = profile("output:hdmi-stereo", 5900, 1, 1);
        auto hdmi2 = profile("output:hdmi-stereo-extra1", 5800, 0, 1);
        auto pro = profile("pro-audio", 1, 1, 3);
        pa_card_profile_info2 *speakerProfiles[] = {&analog}, *hdmiProfiles[] = {&hdmi, &hdmiOnly, &pro}, *hdmi2Profiles[] = {&hdmi2},
                              *micProfiles[] = {&analog, &hdmi};
        auto port = [](const char *name, const char *description, uint32_t priority, int available, int direction, pa_card_profile_info2 **profiles, uint32_t n) {
            pa_card_port_info p{};
            p.name = name;
            p.description = description;
            p.priority = priority;
            p.available = available;
            p.direction = direction;
            p.profiles2 = profiles;
            p.n_profiles = n;
            return p;
        };
        auto speaker = port("analog-output-speaker", "Speakers", 10000, PA_PORT_AVAILABLE_UNKNOWN, PA_DIRECTION_OUTPUT, speakerProfiles, 1);
        auto jack = port("analog-output-headphones", "Headphones", 9900, PA_PORT_AVAILABLE_NO, PA_DIRECTION_OUTPUT, speakerProfiles, 1);
        auto monitor = port("hdmi-output-0", "HDMI / DisplayPort", 5900, PA_PORT_AVAILABLE_YES, PA_DIRECTION_OUTPUT, hdmiProfiles, 3);
        auto noMonitor = port("hdmi-output-1", "HDMI / DisplayPort 2", 5800, PA_PORT_AVAILABLE_NO, PA_DIRECTION_OUTPUT, hdmi2Profiles, 1);
        auto mic = port("analog-input-mic", "Microphone", 8700, PA_PORT_AVAILABLE_UNKNOWN, PA_DIRECTION_INPUT, micProfiles, 2);
        monitor.proplist = pa_proplist_new();
        pa_card_port_info *ports[] = {&jack, &mic, &monitor, &noMonitor, &speaker};
        pa_card_info card{};
        card.name = "alsa_card.pci-0000_00_1f.3";
        card.proplist = pa_proplist_new();
        pa_proplist_sets(card.proplist, "device.api", "alsa");
        pa_proplist_sets(card.proplist, "device.description", "Built-in Audio");
        card.ports = ports;
        card.n_ports = 5;

        card.active_profile2 = &analog;
        auto unnamed = PulseAudioClient::OtherProfileOutputs(card);
        pa_proplist_sets(monitor.proplist, "device.product.name", "DELL U2720Q"); // what PipeWire reads from the monitor's ELD
        auto fromSpeakers = PulseAudioClient::OtherProfileOutputs(card);
        card.active_profile2 = &hdmi;
        auto fromHdmi = PulseAudioClient::OtherProfileOutputs(card);
        pa_proplist_sets(card.proplist, "device.api", "bluez5");
        bool bluetooth = PulseAudioClient::OtherProfileOutputs(card).empty();
        pa_proplist_free(card.proplist);
        pa_proplist_free(monitor.proplist);

        Test("Other profile: HDMI next to the speakers, its best profile, by the monitor's name",
             fromSpeakers.size() == 1 && fromSpeakers[0].sink == "alsa_card.pci-0000_00_1f.3#output:hdmi-stereo+input:analog-stereo" &&
             fromSpeakers[0].name == "DELL U2720Q");
        Test("Other profile: a monitor without a name by its port and card",
             unnamed.size() == 1 && unnamed[0].name == "HDMI / DisplayPort (Built-in Audio)");
        Test("Other profile: from HDMI the speakers, not the empty jack or the unplugged HDMI",
             fromHdmi.size() == 1 && fromHdmi[0].sink == "alsa_card.pci-0000_00_1f.3#output:analog-stereo+input:analog-stereo" &&
             fromHdmi[0].name == "Speakers (Built-in Audio)");
        Test("Other profile: none for a Bluetooth card", bluetooth);
    }

    // AirPods unpaired while the daemon runs: their capabilities unsubscribe from AapDevice's events, which must
    // still be there (a use-after-free before; an ASan build reports it, a plain one may crash or not)
    {
        auto path = std::filesystem::temp_directory_path() / "mypods-selftest-unpair.toml";
        {
            auto info = std::make_shared<DBusDeviceInfo>("00:00:00:00:00:02", "AirPods", false);
            std::shared_ptr<Device> pods = AapDevice::Create(info, std::make_shared<PulseAudioClient>(), std::make_shared<SettingsService>(path.string()), nullptr);
        }
        Test("AirPods unpaired: device released cleanly", true);
        std::filesystem::remove(path);
    }

    // Headphones that never report a battery level show none, not a made-up 100 %
    {
        auto path = std::filesystem::temp_directory_path() / "mypods-selftest-battery.toml";
        {
            auto info = std::make_shared<DBusDeviceInfo>("00:00:00:00:00:03", "Headphones", true);
            auto headphones = BhfDevice::Create(info, std::make_shared<PulseAudioClient>(), std::make_shared<SettingsService>(path.string()));
            bool none = !headphones->GetAsJson()["capabilities"].contains("battery");
            info->GetHandsFreeBatteryStatus().SetValue(40); // what BlueZ's Battery1 reports
            auto battery = headphones->GetAsJson()["capabilities"]["battery"];
            Test("Battery: none until the headphones report one, then theirs", none && battery["single"]["battery"] == 40);
        }
        std::filesystem::remove(path);
    }
#else
    // wired headphones on Windows: endpoints as a ThinkPad with Intel's Bluetooth offload and a Cirrus jack lists them
    {
        auto wired = [](unsigned formFactor, const char *enumerator, const char *bluetooth, const char *name, const char *adapter) {
            return PulseAudioClient::WiredHeadphones({"{0.0.0.00000000}.{57cec976-8ead-425d-9773-0269fea02b0a}", formFactor, enumerator, "", bluetooth, name, adapter});
        };
        auto usb = wired(5, "USB", "", "Kopfhörer", "Jabra EVOLVE LINK MS");
        auto jack = wired(5, "SOUNDWIRE", "", "Headset Earphone", "Cirrus Logic XU");
        bool a2dp = !wired(3, "BTHENUM", "", "Kopfhörer", "Parrot x Chris");
        bool offload = !wired(3, "INTELAUDIO", "{1}.BTHENUM\\{0000110B-0000-1000-8000-00805F9B34FB}_VID&00010043_PID&A003\\7&39F1C7F&0&A0143D1F0BE1_C00000000",
                              "Kopfhörer", "Intel® Smart Sound Technologie für Bluetooth® Audio");
        bool speakers = !wired(1, "SOUNDWIRE", "", "Lautsprecher", "Cirrus Logic XU");
        Test("Wired headphones (Windows): USB headset by product", usb && usb->usb && usb->name == "Jabra EVOLVE LINK MS");
        Test("Wired headphones (Windows): jack by its endpoint", jack && !jack->usb && jack->name == "Headset Earphone");
        Test("Wired headphones (Windows): not Bluetooth, not speakers", a2dp && offload && speakers);
    }
#endif

    // Equalizer APO section: the endpoint's GUID, the pre-gain, crossfeed as virtual channels, no 0 dB filters
    {
        EffectsConfig config;
        config.eq = *AudioEffects::Preset("Bass Booster");
        config.crossfeed = true;
        auto section = AudioEffects::ApoSection("{0.0.0.00000000}.{57cec976-8ead-425d-9773-0269fea02b0a}", "Jabra\nEVOLVE", config);
        config.crossfeed = false;
        config.hearing[1][0] = 4;
        auto plain = AudioEffects::ApoSection("{57cec976-8ead-425d-9773-0269fea02b0a}", "Jabra", config);
        auto right = plain.substr(plain.find("Channel: R"));
        Test("Equalizer APO: device by GUID, pre-gain, one name line",
             section.starts_with("# JabraEVOLVE\nDevice: {57cec976-8ead-425d-9773-0269fea02b0a}\nChannel: all\nPreamp: -"));
        Test("Equalizer APO: EQ bands, flat ones left out",
             section.find("Filter: ON PK Fc 32.00 Hz Gain 5.50 dB Q 1.41\n") != std::string::npos && section.find("Gain 0.00 dB") == std::string::npos);
        Test("Equalizer APO: crossfeed only when on",
             section.find("Copy: L=L R=R XL=L XR=R\nChannel: XL XR\nFilter: ON LPQ Fc 700.00 Hz Q 0.50\nCopy: L=L+-0.3733*XL+0.3733*XR R=R+-0.3733*XR+0.3733*XL\n") != std::string::npos &&
             plain.find("Copy:") == std::string::npos);
        Test("Equalizer APO: the hearing profile per ear",
             right.find("Filter: ON PK Fc 250.00 Hz Gain 4.00 dB Q 1.41") != std::string::npos &&
             plain.substr(0, plain.find("Channel: R")).find("Fc 250.00 Hz Gain 4.00") == std::string::npos);
    }
}

void TestsCore::Test(const char *name, bool ok)
{
    if (!ok)
        failures++;
    Logger::Info("%-50s %s", name, ok ? "OK" : "FAILED");
}
