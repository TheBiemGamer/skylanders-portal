#include "portal_rex/portal_rex.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <rex/cvar.h>
#include <rex/kernel/xam/noncontroller.h>
#include <rex/ui/keybinds.h>
#include <rex/logging.h>

#include "portal/figure_catalog.h"
#include "portal/figure_file.h"
#include "portal/figure_stats.h"
#include "portal/hybrid/real_portal_bridge.h"
#include "portal/portal_device.h"
#include "portal/portal_mode.h"
#include "portal/traffic_log.h"
#include "portal/software/software_portal.h"
#include "portal/text.h"
#include "portal/utf8_path.h"
#include "portal/usb/usb_portal.h"
#include "portal/usb/xbox360_portal.h"
#include "portal/xam_bridge.h"
#include "portal/xbox_frame.h"
#include "portal_rex/portal_overlay_dialog.h"
#include "portal_rex/sdl_audio_sink.h"

REXCVAR_DEFINE_STRING(portal_mode, "hybrid", "Portal",
                      "Portal backend: 'hybrid' (the default: the portal menu, and a real Portal of "
                      "Power over USB as soon as one is plugged in), 'software' (the menu only), "
                      "'usb' (a real portal only -- no driver changes needed), or 'none'")
    .allowed({"software", "usb", "hybrid", "none"});
REXCVAR_DEFINE_STRING(portal_audio, "auto", "Portal",
                      "Portal speaker audio: 'auto' (the real portal's speaker in usb mode, PC "
                      "speakers in software mode) or 'off'")
    .allowed({"auto", "off"});
REXCVAR_DEFINE_DOUBLE(portal_speaker_volume, 1.0, "Portal",
                      "Volume of portal speaker audio played on the PC (software mode), 0.0 to 1.0");
REXCVAR_DEFINE_BOOL(portal_test_figure, false, "Portal",
                    "Development: put an all-zero figure on the portal (the game reports it as a "
                    "problem toy)");
REXCVAR_DEFINE_STRING(portal_figure, "", "Portal",
                      "Path to a raw 1024-byte figure dump to put on the portal (slot 0) at "
                      "startup. Changes the game makes to it are saved back to this file.");
REXCVAR_DEFINE_STRING(portal_figures_dir, "", "Portal",
                      "Folder to search for .dump figure files for the in-game figure picker "
                      "(F6). Searched recursively; only used by the overlay.");

namespace {

std::atomic<skylanders::portal::PortalDevice*> g_portal{nullptr};
std::atomic<skylanders::portal::SoftwarePortal*> g_software_portal{nullptr};
std::atomic<skylanders::portal::UsbPortal*> g_usb_portal{nullptr};
// A real Xbox 360 portal on WinUSB (portal/usb/xbox360_portal.h), set by the USB mode when no HID
// portal opens: the game's frames then go to it unchanged, bypassing g_portal and the bridge.
std::atomic<skylanders::portal::Xbox360Portal*> g_xbox360{nullptr};
// The hybrid bridge has a real portal of either kind (RealPortalConnected).
std::atomic<bool> g_bridge_has_real{false};

// The game's last ready ('R') and activate ('A') commands, whichever portal they went to. A portal made by a live
// portal_mode switch starts switched off and the game doesn't set it up again (tsapZ, 2026-11-11): the new portal
// gets these two first (ReplayGameSetup, UsbHotPlugPortal).
std::mutex g_game_setup_mutex;
std::optional<skylanders::portal::Report> g_game_ready;     // guarded by g_game_setup_mutex
std::optional<skylanders::portal::Report> g_game_activate;  // guarded by g_game_setup_mutex

// Keeps an R or A of the game's (a command frame: 0B 14, then the report).
void NoteGameSetup(std::span<const uint8_t> buffer) {
  if (buffer.size() < 3 || buffer[0] != skylanders::portal::kFrameHeader0 ||
      buffer[1] != skylanders::portal::kFrameHeader1 || (buffer[2] != 'R' && buffer[2] != 'A')) {
    return;
  }
  std::array<uint8_t, skylanders::portal::kFrameSize> frame{};
  std::memcpy(frame.data(), buffer.data(), std::min(buffer.size(), frame.size()));
  const std::optional<skylanders::portal::Report> report = skylanders::portal::ReportFromFrame(frame.data());
  if (!report) return;
  std::lock_guard<std::mutex> lock(g_game_setup_mutex);
  ((*report)[0] == 'R' ? g_game_ready : g_game_activate) = *report;
}

struct GameSetup {
  std::optional<skylanders::portal::Report> ready;
  std::optional<skylanders::portal::Report> activate;
};
GameSetup LastGameSetup() {
  std::lock_guard<std::mutex> lock(g_game_setup_mutex);
  return {g_game_ready, g_game_activate};
}

// Set once a game hook has sent clean speaker PCM (SubmitSpeakerPcm).
std::atomic<bool> g_speaker_pcm_tap{false};

// The last failed figure save (see FigureSaveError). Written by the game's portal thread, read by
// the UI thread.
std::mutex g_save_error_mutex;
std::string g_save_error;
std::filesystem::path g_save_error_file;

// Forwards the game's XamInputNonControllerGetRaw/SetRaw(Ex) calls (through the SDK's handler
// hook) to whichever portal is active right now. g_portal is re-read on every call, so a live
// portal_mode switch takes effect on the next poll.
class XamPortalHandler final : public rex::kernel::xam::NonControllerHandler {
 public:
  uint32_t Read(uint32_t device_id, std::span<uint8_t> buffer, uint32_t& bytes_read,
                uint16_t& state) override {
    (void)device_id;
    std::lock_guard<std::mutex> lock(mu_);
    if (skylanders::portal::Xbox360Portal* x360 = LiveXbox360()) {
      if (!x360->Read(buffer, bytes_read)) return skylanders::portal::kXamDeviceNotConnected;
      if (bytes_read >= skylanders::portal::kFrameSize) {
        if (auto reply = skylanders::portal::ReportFromFrame(buffer.data())) x360_traffic_.OnReply(*reply);
      }
      state = bytes_read ? 1 : 0;
      return skylanders::portal::kXamSuccess;
    }
    return bridge_.Read(g_portal.load(), buffer, bytes_read, state);
  }
  uint32_t Write(uint32_t device_id, std::span<const uint8_t> buffer) override {
    (void)device_id;
    std::lock_guard<std::mutex> lock(mu_);
    NoteGameSetup(buffer);  // for a portal a live switch makes later
    // LED updates ('C') arrive ~10 times a second, and speaker audio (0B 17) constantly; leave
    // them out.
    if (buffer.size() >= 3 && buffer[1] == 0x14 && buffer[2] != 'C') {
      REXLOG_DEBUG("Portal write: {:02x} {:02x} {:02x}", buffer[2],
                   buffer.size() > 3 ? buffer[3] : 0, buffer.size() > 4 ? buffer[4] : 0);
    }
    // With clean PCM from a game hook, the software portal plays that instead of the encoded
    // speaker stream (0B 17).
    if (buffer.size() > 2 && buffer[0] == 0x0B && buffer[1] == 0x17 && g_speaker_pcm_tap.load() &&
        g_software_portal.load()) {
      return skylanders::portal::kXamSuccess;
    }
    if (skylanders::portal::Xbox360Portal* x360 = LiveXbox360()) {
      // Portal speaker off: the Xbox 360 portal's speaker frames don't go out (TrapTeamRecomp #22;
      // the HID portals' audio already stops in UsbHotPlugPortal::WriteAudio).
      if (buffer.size() > 2 && buffer[0] == 0x0B && buffer[1] == 0x17 &&
          REXCVAR_GET(portal_audio) == "off") {
        return skylanders::portal::kXamSuccess;
      }
      if (buffer.size() >= skylanders::portal::kFrameSize) {
        if (auto command = skylanders::portal::ReportFromFrame(buffer.data())) x360_traffic_.OnCommand(*command);
      }
      return x360->Write(buffer) ? skylanders::portal::kXamSuccess : skylanders::portal::kXamDeviceNotConnected;
    }
    return bridge_.Write(g_portal.load(), buffer);
  }

 private:
  // The Xbox 360 portal's commands and replies in plain lines (traffic_log.h; the HID portals have
  // their own in UsbPortal).
  skylanders::portal::PortalTrafficLog x360_traffic_{
      "Xbox 360", [](const std::string& line) { REXLOG_INFO("{}", line); }};
  // The Xbox 360 portal while it works; one that failed is dropped (never freed, like the other
  // portals), and the USB mode's hot-plug retry looks for a portal again.
  static skylanders::portal::Xbox360Portal* LiveXbox360() {
    skylanders::portal::Xbox360Portal* x360 = g_xbox360.load();
    if (x360 && x360->SeemsDisconnected()) {
      REXLOG_WARN("Portal: the Xbox 360 portal appears to have been disconnected; will keep retrying");
      g_xbox360.store(nullptr);
      return nullptr;
    }
    return x360;
  }

  std::mutex mu_;
  skylanders::portal::XamBridge bridge_;
};

XamPortalHandler g_xam_handler;
  // lives for the whole process, like the portals themselves

// Status-report announce dance shared by TransitioningPortal and UsbHotPlugPortal below: mirrors
// SoftwarePortal's own activate/deactivate announce dance (software_portal.cpp: kAddedReports) --
// one fully-empty report, then up to kAddedReports reports with any present slot forced to
// "added" (0b11) instead of "present" (0b01), so the game re-announces (and reloads) it rather
// than silently continuing to show whatever it believed was there. No-ops on non-status reports.
constexpr int kAnnounceAddedReports = 8;  // matches SoftwarePortal's own kAddedReports
enum class AnnouncePhase { kForceEmpty, kForceAdded, kDone };

void ForceStatusEmpty(skylanders::portal::Report& report) {
  for (int i = 1; i <= 4; ++i) report[i] = 0;
}

void ForceStatusPresentToAdded(skylanders::portal::Report& report) {
  for (int byte = 1; byte <= 4; ++byte) {
    uint8_t out = 0;
    for (int pair = 0; pair < 4; ++pair) {
      const int shift = pair * 2;
      const uint8_t state = (report[byte] >> shift) & 0x03;
      out |= static_cast<uint8_t>((state == 0x01 ? 0x03 : state) << shift);
    }
    report[byte] = out;
  }
}

// Advances `phase`/`added_reports` and applies the announce transform to `report` in place.
// Callers own their own phase/counter pair, since TransitioningPortal only ever runs this once
// while UsbHotPlugPortal resets and re-runs it on every reconnect.
void ApplyAnnounceStep(skylanders::portal::Report& report, AnnouncePhase& phase,
                       int& added_reports) {
  if (report[0] != 0x53 || phase == AnnouncePhase::kDone) return;
  if (phase == AnnouncePhase::kForceEmpty) {
    ForceStatusEmpty(report);
    phase = AnnouncePhase::kForceAdded;
    return;
  }
  ForceStatusPresentToAdded(report);
  if (++added_reports >= kAnnounceAddedReports) phase = AnnouncePhase::kDone;
}

// Wraps a freshly-installed PortalDevice for the first few status reports after a portal switch
// (see ApplyAnnounceStep above), then permanent, untouched passthrough. Used for the software
// side of a live switch -- SoftwarePortal doesn't need hot-plug recovery, just the announce.
class TransitioningPortal final : public skylanders::portal::PortalDevice {
 public:
  // `announce` false: the portal holds the figures the game already has, so nothing is announced.
  TransitioningPortal(skylanders::portal::PortalDevice* real, bool announce)
      : real_(real), phase_(announce ? AnnouncePhase::kForceEmpty : AnnouncePhase::kDone) {}

  void Write(const skylanders::portal::Report& report) override { real_->Write(report); }
  void WriteAudio(std::span<const int16_t> pcm) override { real_->WriteAudio(pcm); }

  skylanders::portal::Report Read() override {
    skylanders::portal::Report report = real_->Read();
    ApplyAnnounceStep(report, phase_, added_reports_);
    return report;
  }

 private:
  skylanders::portal::PortalDevice* real_;
  AnnouncePhase phase_;
  int added_reports_ = 0;
};

// Builds a ready-to-use UsbPortal, or nullptr if no matching device is connected. Never stored
// anywhere itself -- callers decide whether to publish it (SwitchPortalMode) or discard it.
skylanders::portal::UsbPortal* SetUpUsbPortal() {
  auto* usb = new skylanders::portal::UsbPortal();  // never freed if published, see below
  if (usb->IsOpen()) return usb;
  delete usb;  // never published anywhere, so nothing else could have seen this one -- safe to free
  // The game itself only says it can't find the portal; the log says why, once a run.
  static std::atomic<bool> hinted{false};
  if (const char* driver = skylanders::portal::UnusablePortalDriver(); driver && !hinted.exchange(true)) {
    REXLOG_WARN("Portal: the portal has the {} driver, which the game can't open (Zadig: WinUSB)", driver);
  }
  return nullptr;
}

// The USB side of a live switch: on top of the same announce dance TransitioningPortal does, this
// one also owns hot-plug recovery. A device that was never found yet (portal_mode set to "usb"
// before anything was plugged in) and a device that was working and got unplugged look the same
// here: "not currently connected, keep retrying." Retries are rate-limited and driven entirely by
// the game's own continuous Read()/Write() polling -- no new thread. A successful (re)connect
// re-runs the announce dance so the game picks up whatever figure is now on the portal instead of
// showing stale state. Never publishes a UsbPortal that failed to open (SetUpUsbPortal already
// frees those), so g_usb_portal only ever points at a real, currently-connected device or null.
class UsbHotPlugPortal final : public skylanders::portal::PortalDevice {
 public:
  // `setup`: the game's R and A from before a live switch (LastGameSetup), sent as for a portal
  // plugged back in.
  explicit UsbHotPlugPortal(const GameSetup& setup = {}) {
    if (setup.ready) {
      last_ready_ = *setup.ready;
      have_ready_ = true;
    }
    if (setup.activate) {
      last_activate_ = *setup.activate;
      have_activate_ = true;
    }
    TryConnect();
  }

  void Write(const skylanders::portal::Report& report) override {
    MaybeReconnect();
    // The game's last ready ('R') and activate ('A') commands, for a portal plugged back in.
    if (report[0] == 'R') {
      last_ready_ = report;
      have_ready_ = true;
    } else if (report[0] == 'A') {
      last_activate_ = report;
      have_activate_ = true;
    }
    if (current_) current_->Write(report);
  }

  void WriteAudio(std::span<const int16_t> pcm) override {
    if (current_ && REXCVAR_GET(portal_audio) != "off") current_->WriteAudio(pcm);
  }

  skylanders::portal::Report Read() override {
    MaybeReconnect();
    if (!current_) {
      if (!was_connected_) return skylanders::portal::Report{};
      // Unplugged: every slot empty, so the figures leave the game instead of staying in it with
      // nothing behind them (Core of Light #60, TheBiemGamer).
      skylanders::portal::Report empty{};
      empty[0] = 0x53;
      empty[5] = unplugged_counter_++;
      empty[6] = 1;
      return empty;
    }
    skylanders::portal::Report report = current_->Read();
    // The answers to the commands replayed for a portal plugged back in aren't the game's: R's,
    // then A's (sent once R is answered, as the game does it). Within a second only, so an answer the
    // game waits for itself is never kept from it.
    const auto now = std::chrono::steady_clock::now();
    if (hide_ready_reply_ && now - replayed_at_ > std::chrono::seconds(1)) hide_ready_reply_ = false;
    if (hide_activate_reply_ && now - replayed_at_ > std::chrono::seconds(1)) hide_activate_reply_ = false;
    if (hide_ready_reply_ && report[0] == 'R') {
      hide_ready_reply_ = false;
      if (have_activate_) {
        current_->Write(last_activate_);
        hide_activate_reply_ = true;
        replayed_at_ = now;
      }
      return skylanders::portal::Report{};
    }
    if (hide_activate_reply_ && report[0] == 'A') {
      hide_activate_reply_ = false;
      return skylanders::portal::Report{};
    }
    ApplyAnnounceStep(report, phase_, added_reports_);
    return report;
  }

 private:
  void TryConnect() {
    current_ = SetUpUsbPortal();
    g_usb_portal.store(current_);
    if (current_) {
      phase_ = AnnouncePhase::kForceEmpty;
      added_reports_ = 0;
      // Plugged in (again) after the game set the portal up: a portal comes up switched off, and the
      // game, which didn't see it go, won't set it up again. Its last R, then its A, are sent for it.
      if (have_ready_) {
        current_->Write(last_ready_);
        hide_ready_reply_ = true;
        hide_activate_reply_ = false;
        replayed_at_ = std::chrono::steady_clock::now();
      }
      REXLOG_INFO("Portal: usb device connected{}", have_ready_ ? " (the game's set-up sent again)" : "");
      was_connected_ = true;
      return;
    }
    // No HID portal: maybe an Xbox 360 one on WinUSB. Once it is set, the XAM handler talks to it
    // directly and this object isn't asked any more until it fails.
    if (!g_xbox360.load()) {
      auto* x360 = new skylanders::portal::Xbox360Portal();  // never freed once published
      if (x360->IsOpen()) {
        g_xbox360.store(x360);
        REXLOG_INFO("Portal: Xbox 360 portal connected (WinUSB)");
      } else {
        delete x360;  // never published, so nothing else could have seen it
      }
    }
  }

  void MaybeReconnect() {
    if (current_ && !current_->SeemsDisconnected()) return;
    if (current_) {
      REXLOG_WARN("Portal: usb device appears to have been disconnected; will keep retrying");
      current_ = nullptr;
      g_usb_portal.store(nullptr);
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - last_attempt_ < std::chrono::seconds(1)) return;  // rate-limit hid_open attempts
    last_attempt_ = now;
    TryConnect();
  }

  skylanders::portal::UsbPortal* current_ = nullptr;  // never freed when replaced, see file comment
  AnnouncePhase phase_ = AnnouncePhase::kForceEmpty;
  int added_reports_ = 0;
  std::chrono::steady_clock::time_point last_attempt_{};
  // Replug recovery (Core of Light #60): the game's last R and A, and which replies to hide.
  skylanders::portal::Report last_ready_{};
  skylanders::portal::Report last_activate_{};
  bool have_ready_ = false;
  bool have_activate_ = false;
  bool hide_ready_reply_ = false;
  bool hide_activate_reply_ = false;
  std::chrono::steady_clock::time_point replayed_at_{};
  bool was_connected_ = false;
  uint8_t unplugged_counter_ = 0;
};

// portal_mode "hybrid" (portal/hybrid/real_portal_bridge.h). The bridge, its thread and the USB
// portal it drives live for the whole process like the portals; switching away stops the thread.
std::atomic<skylanders::portal::RealPortalBridge*> g_bridge{nullptr};
std::atomic<uint32_t> g_bridge_generation{0};
std::mutex g_arrived_mutex;
std::function<void(int)> g_arrived_handler;  // guarded by g_arrived_mutex

// What the game talks to in hybrid mode: the software portal (with the same announce dance as
// TransitioningPortal), its light commands ('C', 'J', 'L') also going to the real portal.
class HybridPortal final : public skylanders::portal::PortalDevice {
 public:
  HybridPortal(skylanders::portal::SoftwarePortal* software,
               skylanders::portal::RealPortalBridge* bridge, bool announce)
      : software_(software), bridge_(bridge), phase_(announce ? AnnouncePhase::kForceEmpty : AnnouncePhase::kDone) {}

  void Write(const skylanders::portal::Report& report) override {
    software_->Write(report);
    if (report[0] == 'C' || report[0] == 'J' || report[0] == 'L') bridge_->OnLight(report);
  }
  void WriteAudio(std::span<const int16_t> pcm) override { software_->WriteAudio(pcm); }
  skylanders::portal::Report Read() override {
    skylanders::portal::Report report = software_->Read();
    ApplyAnnounceStep(report, phase_, added_reports_);
    return report;
  }

 private:
  skylanders::portal::SoftwarePortal* software_;
  skylanders::portal::RealPortalBridge* bridge_;
  AnnouncePhase phase_;
  int added_reports_ = 0;
};

// Drives the bridge every few milliseconds and keeps looking for the USB portal (once a second)
// while none is connected; ends when another portal mode takes over.
// A real Xbox 360 portal (WinUSB) for the hybrid bridge, which speaks reports: the portal's frames
// are a two-byte header and the report (xbox_frame.h). "Both" only ever looked for the HID portals
// (TrapTeamRecomp #22). Its own thread queues the answers, so Read never waits.
class Xbox360BridgeDevice final : public skylanders::portal::PortalDevice {
 public:
  explicit Xbox360BridgeDevice(skylanders::portal::Xbox360Portal* x360) : x360_(x360) {}

  void Write(const skylanders::portal::Report& report) override {
    std::array<uint8_t, skylanders::portal::kFrameSize> frame{};
    skylanders::portal::FrameFromReport(report, frame.data());
    x360_->Write(frame);
  }

  skylanders::portal::Report Read() override {
    std::array<uint8_t, skylanders::portal::kFrameSize> frame{};
    uint32_t bytes_read = 0;
    if (x360_->Read(frame, bytes_read) && bytes_read >= skylanders::portal::kFrameSize) {
      if (auto report = skylanders::portal::ReportFromFrame(frame.data())) return *report;
    }
    return {};
  }

  bool SeemsDisconnected() const { return x360_->SeemsDisconnected(); }

 private:
  skylanders::portal::Xbox360Portal* x360_;
};

void BridgeThread(skylanders::portal::RealPortalBridge* bridge, uint32_t generation) {
  skylanders::portal::UsbPortal* usb = nullptr;
  Xbox360BridgeDevice* x360 = nullptr;  // never freed, like every portal
  auto last_attempt = std::chrono::steady_clock::now() - std::chrono::seconds(10);
  while (g_bridge_generation.load() == generation) {
    if (usb && usb->SeemsDisconnected()) {
      REXLOG_WARN("Hybrid portal: the USB portal seems unplugged; looking for it again");
      usb = nullptr;  // never freed, like every portal
      g_usb_portal.store(nullptr);
    }
    if (x360 && x360->SeemsDisconnected()) {
      REXLOG_WARN("Hybrid portal: the Xbox 360 portal seems unplugged; looking for it again");
      x360 = nullptr;
    }
    if (!usb && !x360 && std::chrono::steady_clock::now() - last_attempt >= std::chrono::seconds(1)) {
      last_attempt = std::chrono::steady_clock::now();
      usb = SetUpUsbPortal();
      g_usb_portal.store(usb);
      if (!usb) {
        // Not g_xbox360: that would send the game's frames to the portal past the bridge.
        auto* portal = new skylanders::portal::Xbox360Portal();
        if (portal->IsOpen()) {
          x360 = new Xbox360BridgeDevice(portal);
          REXLOG_INFO("Hybrid portal: Xbox 360 portal found (WinUSB)");
        } else {
          delete portal;  // never published, so nothing else could have seen it
        }
      }
    }
    g_bridge_has_real.store(usb != nullptr || x360 != nullptr);
    if (usb) {
      bridge->Step(usb);
    } else {
      bridge->Step(x360);
    }
    // While a command waits for its reply, Step again right away: a block then takes the portal's
    // own ~11 ms, not that plus this sleep (~15 ms on Windows at the default timer resolution). The
    // HID read waits up to 1 ms itself; the WinUSB and Xbox 360 reads don't, so with those this
    // spins until the reply is in, only while a figure is read or written.
    if (bridge->Busy()) {
      std::this_thread::yield();
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
  }
  g_bridge_has_real.store(false);
  bridge->Step(nullptr);  // takes the copies off
}

// Keeps a copy of a figure file before the game first saves over it in this run, and again when the
// last copy is 30 minutes old (the game writes several blocks a second while it plays, a copy each
// time would be far too many): Backups\Figures next to the figures folder in use, the newest
// portal::kFigureBackups per figure (portal/figure_file.h).
void BackUpBeforeFirstSave(const std::filesystem::path& file) {
  static std::mutex mutex;
  static std::map<std::filesystem::path, std::chrono::steady_clock::time_point> last_copy;
  const auto now = std::chrono::steady_clock::now();
  {
    std::lock_guard<std::mutex> lock(mutex);
    auto it = last_copy.find(file);
    if (it != last_copy.end() && now - it->second < std::chrono::minutes(30)) return;
    last_copy[file] = now;
  }
  // The figures folder in use (InstallPortal always sets it): the data folder's Figures normally,
  // a scripted run's own copy in a test, so a test never writes into the owner's data folder.
  const std::filesystem::path dir =
      skylanders::portal::FigureBackupDir(file, skylanders::Utf8ToPath(REXCVAR_GET(portal_figures_dir)));
  const std::filesystem::path copy = skylanders::portal::BackUpFigureFile(file, dir);
  if (copy.empty()) {
    REXLOG_WARN("Portal: could not back up a figure file before saving it");
  } else {
    REXLOG_INFO("Portal: backed up a figure file before saving it (Backups\\Figures)");
  }
}

// Plays the software portal's speaker on the PC, or not, at portal_audio and portal_speaker_volume.
// Called again when either changes, so both apply live.
void ApplyPortalAudio(skylanders::portal::SoftwarePortal* software) {
  if (!software) return;
  skylanders::SdlPortalAudioSink* sink = nullptr;
  if (REXCVAR_GET(portal_audio) != "off") {
    // Opened at first use and kept for the whole process, like the portals themselves.
    static std::unique_ptr<skylanders::SdlPortalAudioSink> opened = skylanders::SdlPortalAudioSink::Open();
    sink = opened.get();
  }
  if (sink) sink->SetVolume(float(REXCVAR_GET(portal_speaker_volume)));
  software->SetAudioSink(sink);
}

// Builds a ready-to-use SoftwarePortal, wired the same way regardless of whether this is the
// startup portal or a live switch back into software mode from the settings (F4).
skylanders::portal::SoftwarePortal* SetUpSoftwarePortal() {
  auto* software = new skylanders::portal::SoftwarePortal();  // intentionally never freed, see below
  // The source path each slot's figure was loaded from (if any) is tracked by SoftwarePortal
  // itself, set atomically with the figure's data — see PlaceFigure's doc comment for why that
  // matters. This callback just saves whatever source it is handed.
  software->SetWriteCallback([](int slot, const skylanders::portal::FigureData& data,
                                const std::optional<std::filesystem::path>& source) {
    // In hybrid mode a copy of a real figure also goes back onto the real one.
    if (skylanders::portal::RealPortalBridge* bridge = g_bridge.load()) {
      bridge->OnEmulatedWrite(slot, data);
    }
    if (!source) return;  // this slot's figure did not come from a file
    BackUpBeforeFirstSave(*source);
    const bool saved = skylanders::portal::SaveFigureFileAtomic(*source, data);
    std::lock_guard<std::mutex> lock(g_save_error_mutex);
    if (saved) {
      REXLOG_INFO("Portal: saved changes back to slot {}'s figure file", slot);
      if (g_save_error_file == *source) {
        g_save_error.clear();
        g_save_error_file.clear();
      }
    } else {
      REXLOG_WARN("Portal: could not save changes back to slot {}'s figure file", slot);
      g_save_error = "Could not save " + skylanders::Utf8Path(source->filename()) +
                     ", so its progress is not being kept. Check that the file is not read-only "
                     "or open in another program.";
      g_save_error_file = *source;
    }
  });
  // Trace-log every 'Q'/'W' figure block, matching UsbPortal's own research logging, so both
  // backends produce comparable "Portal figure research: ..." lines for the future offset
  // research phase (see figure_stats.h).
  software->SetResearchLogCallback([](const char* op, int slot, int block, const uint8_t* data,
                                      size_t n) {
    REXLOG_TRACE("Portal figure research: software slot {} block {} {} -> {}", slot, block, op,
                skylanders::HexBytes(data, n));
  });
  ApplyPortalAudio(software);
  return software;
}

// A live switch to the software or hybrid portal: the game's last R and A go to the new portal before the game polls
// it, so it is switched on like the one before and reports its figures. Their replies are taken off again here: the
// game didn't ask. Nothing at startup, before the game has sent anything.
void ReplayGameSetup(skylanders::portal::SoftwarePortal* software) {
  const GameSetup setup = LastGameSetup();
  int replies = 0;
  for (const std::optional<skylanders::portal::Report>& command : {setup.ready, setup.activate}) {
    if (!command) continue;
    software->Write(*command);
    ++replies;
  }
  for (int i = 0; i < replies; ++i) software->Read();
  if (replies) REXLOG_INFO("Portal: the game's set-up sent again to the new portal");
}

// Switches the active portal to `mode`, live -- called both once at startup and again every time
// the portal_mode cvar changes afterward (e.g. from the F4 Settings overlay). The previous
// PortalDevice, if any, is never freed: the game's hook thread reads g_portal via a fresh
// .load() on every single call rather than caching it (see XamPortalHandler above), so
// swapping which pointer it sees is already safe, but deleting the old object out from under a
// hook call that might still be mid-flight on it would not be -- the same reasoning that already
// kept every portal alive for the whole process before this function could ever be called twice.
// On failure (unknown mode, or USB requested but not found), logs a warning and leaves whatever
// was already active running, rather than dropping to no portal.
void SwitchPortalMode(std::string_view mode_text) {
  const auto mode = skylanders::portal::ParsePortalMode(mode_text);
  if (!mode) {
    REXLOG_WARN("Unknown portal_mode '{}'; leaving the current portal active (use 'software', "
                "'usb', or 'none')",
                mode_text);
    return;
  }
  // The menu's figures stay on the portal when the new mode has a virtual side too. Copies of real
  // figures and copies still loading stay behind: the new bridge, if any, copies them again.
  struct Carried {
    int slot;
    skylanders::portal::FigureData data;
    std::optional<std::filesystem::path> source;
  };
  std::vector<Carried> carried;
  skylanders::portal::SoftwarePortal* old_software = g_software_portal.load();
  if (old_software && (*mode == skylanders::portal::PortalMode::kSoftware ||
                       *mode == skylanders::portal::PortalMode::kHybrid)) {
    skylanders::portal::RealPortalBridge* old_bridge = g_bridge.load();
    for (int slot = 0; slot < skylanders::portal::kMaxFigures; ++slot) {
      if (old_software->IsLoading(slot) || (old_bridge && old_bridge->IsCopySlot(slot))) continue;
      if (auto data = old_software->Figure(slot)) carried.push_back({slot, *data, old_software->Source(slot)});
    }
  }
  // Whatever comes next, a running bridge stops (its thread sees the new generation).
  g_bridge_generation.fetch_add(1);
  g_bridge.store(nullptr);
  g_xbox360.store(nullptr);  // only the USB mode looks for one (UsbHotPlugPortal)
  if (*mode == skylanders::portal::PortalMode::kNone) {
    g_portal.store(nullptr);
    g_software_portal.store(nullptr);
    g_usb_portal.store(nullptr);
    REXLOG_INFO("Portal: none");
    return;
  }
  if (*mode == skylanders::portal::PortalMode::kUsb) {
    // g_software_portal is null in this mode: it is a SoftwarePortal-only status handle (used by
    // GetSoftwarePortal() for the figure-picker overlay), and there is no software portal active.
    // Installed even if no device is found right now -- UsbHotPlugPortal keeps retrying on its
    // own (checked known Skylanders portal VID/PIDs), including for a device plugged in later;
    // it maintains g_usb_portal itself, pointing at a real connected device or null, never a
    // failed/abandoned one. REXLOG_WARN("no USB portal found") intentionally isn't logged here
    // the way the old one-shot version of this branch did -- UsbHotPlugPortal would repeat that
    // warning every retry (once a second) while nothing is plugged in, which is not a real
    // problem worth spamming the log over.
    g_software_portal.store(nullptr);
    g_portal.store(new UsbHotPlugPortal(LastGameSetup()));  // never freed, see this function's comment
    REXLOG_INFO("Portal: usb");
    return;
  }

  skylanders::portal::SoftwarePortal* software = SetUpSoftwarePortal();
  for (const Carried& c : carried) software->PlaceFigure(c.slot, c.data, c.source);
  ReplayGameSetup(software);  // before anything can see it
  software->SettleFigures();
  const bool announce = carried.empty();
  if (!announce) REXLOG_INFO("Portal: {} figure(s) stay on the portal", carried.size());
  g_usb_portal.store(nullptr);
  g_software_portal.store(software);
  if (*mode == skylanders::portal::PortalMode::kHybrid) {
    // Copies of the real figures are backed up next to the menu's figure files.
    const std::string dir_utf8 = REXCVAR_GET(portal_figures_dir);
    skylanders::portal::RealPortalBridge::Options options;
    if (!dir_utf8.empty()) options.backup_dir = skylanders::Utf8ToPath(dir_utf8) / "real";
    options.log = [](const std::string& text) { REXLOG_INFO("{}", text); };
    options.on_backup_in_use = [](const std::string& name) {
      REXLOG_WARN("Hybrid portal: {} left out: its backup file is already on the portal from the figure library", name);
    };
    options.on_arrived = [](int slot) {
      std::function<void(int)> handler;
      {
        std::lock_guard lock(g_arrived_mutex);
        handler = g_arrived_handler;
      }
      if (handler) handler(slot);
    };
    auto* bridge = new skylanders::portal::RealPortalBridge(software, std::move(options));
    g_bridge.store(bridge);
    g_portal.store(new HybridPortal(software, bridge, announce));  // never freed, see this function's comment
    std::thread(BridgeThread, bridge, g_bridge_generation.load()).detach();
    REXLOG_INFO("Portal: hybrid (portal menu and real portal)");
    return;
  }
  g_portal.store(new TransitioningPortal(software, announce));  // never freed, see this function's comment
  REXLOG_INFO("Portal: software");
}

}  // namespace

namespace skylanders {

void InstallPortal(const std::filesystem::path& default_figures_dir) {
  if (REXCVAR_GET(portal_figures_dir).empty()) {
    std::error_code ec;
    std::filesystem::create_directories(default_figures_dir, ec);
    const auto u8 = default_figures_dir.u8string();
    REXCVAR_SET(portal_figures_dir, std::string(reinterpret_cast<const char*>(u8.data()), u8.size()));
  }

  SwitchPortalMode(REXCVAR_GET(portal_mode));

  // The startup-only --portal_figure/--portal_test_figure flags only make sense once, for the
  // portal this process actually boots into; a later live switch carries the figures already on the
  // portal over instead.
  if (portal::SoftwarePortal* software = g_software_portal.load()) {
    const std::string figure_path = REXCVAR_GET(portal_figure);
    if (!figure_path.empty()) {
      if (!PlaceFigureFromFile(0, Utf8ToPath(figure_path))) {
        REXLOG_WARN("Portal: cannot load '{}' (it must be a regular file of exactly {} bytes); "
                    "running with an empty portal",
                    figure_path, portal::kFigureSize);
      }
    } else if (REXCVAR_GET(portal_test_figure)) {
      software->PlaceFigure(0, portal::FigureData{});
      REXLOG_WARN("Portal: placed an all-zero test figure in slot 0");
    }
  }

  // Live-switch: whenever portal_mode changes after startup (e.g. from the F4 Settings overlay),
  // swap the active portal the same way. Registered once, here, at process lifetime -- never
  // unregistered, matching this project's existing "portal lives for the whole process" pattern.
  rex::cvar::RegisterChangeCallback(
      "portal_mode", [](std::string_view, std::string_view new_value) { SwitchPortalMode(new_value); });
  for (const char* name : {"portal_audio", "portal_speaker_volume"}) {
    rex::cvar::RegisterChangeCallback(
        name, [](std::string_view, std::string_view) { ApplyPortalAudio(g_software_portal.load()); });
  }

  // Route the game's raw portal I/O here. Stays registered in every mode, including "none" (the
  // bridge then answers "device not connected"), so live portal_mode switches just work.
  rex::kernel::xam::RegisterNonControllerHandler(&g_xam_handler);
}

bool PlaceFigureFromFile(int slot, const std::filesystem::path& path, std::string* error) {
  auto Fail = [&](std::string msg) {
    REXLOG_WARN("Portal: not placed in slot {}: {}", slot, msg);
    if (error) *error = std::move(msg);
    return false;
  };
  portal::SoftwarePortal* software = g_software_portal.load();
  if (!software) return Fail("The virtual portal isn't active.");
  const std::string name = Utf8Path(path.filename());
  auto figure = portal::LoadFigureFile(path);
  if (!figure) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return Fail(name + " no longer exists. Press Rescan.");
    return Fail(name + " is not a figure file: it must be exactly " +
                std::to_string(portal::kFigureSize) + " bytes.");
  }
  if (const int holder = software->SlotWithSource(path); holder != -1 && holder != slot) {
    return Fail(name + " is already on the portal, in slot " + std::to_string(holder) + ".");
  }
  if (!software->PlaceFigure(slot, *figure, path)) return Fail("Could not place " + name + ".");
  return true;
}

bool RemoveFigureFromSlot(int slot) {
  portal::SoftwarePortal* software = g_software_portal.load();
  if (!software) return false;
  return software->RemoveFigure(slot);
}

bool CreateAndPlaceFigure(int slot, const portal::SkylanderInfo& sky, std::string* error) {
  auto Fail = [&](std::string msg) {
    if (error) *error = std::move(msg);
    return false;
  };
  portal::SoftwarePortal* software = g_software_portal.load();
  if (!software) return Fail("The virtual portal isn't active.");
  const std::string dir_utf8 = REXCVAR_GET(portal_figures_dir);
  if (dir_utf8.empty()) return Fail("No figures folder is set.");

  const std::filesystem::path game_dir = Utf8ToPath(dir_utf8) / std::string(sky.game);
  std::error_code ec;
  std::filesystem::create_directories(game_dir, ec);
  if (ec) return Fail("Could not create the folder " + Utf8Path(game_dir) + ".");

  const std::filesystem::path path = portal::UniqueFigurePath(game_dir, sky.name);
  portal::FigureData data = portal::CreateBlankFigure(sky.id, sky.variant);
  // A Spyro's Adventure chase figure starts as it leaves its pack: level 5, 2100 gold (tsapZ, Core of Light #215).
  if (portal::IsMadeChaseTwin(&sky) &&
      !portal::CreateFigureSaveArea(data, portal::kChaseStartGold, portal::kChaseStartXp)) {
    REXLOG_WARN("Portal: {} made without its level 5 and gold", sky.name);
  }
  if (!portal::SaveFigureFileAtomic(path, data)) return Fail("Could not write " + Utf8Path(path) + ".");
  return PlaceFigureFromFile(slot, path, error);
}

bool CreateAndPlaceVillainTrap(int slot, const portal::TrapVillain& villain, std::string* error) {
  auto Fail = [&](std::string msg) {
    if (error) *error = std::move(msg);
    return false;
  };
  portal::SoftwarePortal* software = g_software_portal.load();
  if (!software) return Fail("The virtual portal isn't active.");
  const std::string dir_utf8 = REXCVAR_GET(portal_figures_dir);
  if (dir_utf8.empty()) return Fail("No figures folder is set.");

  const uint16_t trap_variant = portal::DefaultTrapVariant(villain.trap_id);
  const auto data = trap_variant ? portal::CreateTrapWithVillain(villain.trap_id, trap_variant, villain)
                                 : std::nullopt;
  if (!data) return Fail("No trap is known for " + std::string(villain.name) + ".");

  const std::filesystem::path game_dir = Utf8ToPath(dir_utf8) / "Trap Team";
  std::error_code ec;
  std::filesystem::create_directories(game_dir, ec);
  if (ec) return Fail("Could not create the folder " + Utf8Path(game_dir) + ".");

  const std::filesystem::path path = portal::UniqueFigurePath(game_dir, villain.name);
  if (!portal::SaveFigureFileAtomic(path, *data)) return Fail("Could not write " + Utf8Path(path) + ".");
  return PlaceFigureFromFile(slot, path, error);
}

portal::SoftwarePortal* GetSoftwarePortal() { return g_software_portal.load(); }

portal::UsbPortal* GetUsbPortal() { return g_usb_portal.load(); }

std::vector<uint32_t> RealPortalUids() {
  portal::RealPortalBridge* bridge = g_bridge.load();
  return bridge ? bridge->RealUids() : std::vector<uint32_t>{};
}

bool IsRealPortalCopy(int slot) {
  portal::RealPortalBridge* bridge = g_bridge.load();
  return bridge && bridge->IsCopySlot(slot);
}

void SetRealFigureArrivedHandler(std::function<void(int slot)> handler) {
  std::lock_guard lock(g_arrived_mutex);
  g_arrived_handler = std::move(handler);
}

void TurnRealPortalLightsOff() {
  // The bridge forgets the game's lights first, so none it still holds goes out after.
  if (portal::RealPortalBridge* bridge = g_bridge.load()) bridge->DropLights();
  portal::UsbPortal* usb = g_usb_portal.load();
  if (!usb) return;
  if (const int lights = usb->LightsOff(); lights > 0) {
    REXLOG_INFO("Portal: the real portal's lights off on closing ({} the game had set)", lights);
  }
}

bool RealPortalConnected() {
  return g_usb_portal.load() != nullptr || g_xbox360.load() != nullptr || g_bridge_has_real.load();
}

std::optional<portal::FigureData> ReadRealFigureBlocks(int slot) {
  portal::UsbPortal* usb = g_usb_portal.load();
  if (!usb) return std::nullopt;
  return usb->CachedFigureData(slot);
}

bool DumpRealFigureToFile(int slot, std::filesystem::path* saved_path, std::string* error) {
  auto Fail = [&](std::string_view msg) {
    if (error) *error = std::string(msg);
    return false;
  };

  portal::UsbPortal* usb = g_usb_portal.load();
  if (!usb) return Fail("no active USB portal");

  const std::string dir_utf8 = REXCVAR_GET(portal_figures_dir);
  if (dir_utf8.empty()) return Fail("no figures folder set (portal_figures_dir)");

  std::string dump_error;
  auto data = usb->DumpFigure(slot, &dump_error);
  if (!data) return Fail(dump_error);

  const uint16_t id = portal::ReadFigureId(*data);
  const uint16_t variant = portal::ReadFigureVariant(*data);
  const auto* sky = portal::FindSkylander(id, variant);
  const std::string game = sky ? std::string(sky->game) : std::string();
  const std::string name =
      sky ? std::string(sky->name)
          : "Unknown id" + std::to_string(id) + " variant" + std::to_string(variant);

  const std::filesystem::path dir = game.empty() ? Utf8ToPath(dir_utf8) : Utf8ToPath(dir_utf8) / game;
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec) return Fail("could not create the figures folder");

  const std::filesystem::path path = portal::UniqueFigurePath(dir, name);
  if (!portal::SaveFigureFileAtomic(path, *data)) return Fail("could not save the dump file");

  if (saved_path) *saved_path = path;
  return true;
}

}  // namespace skylanders

namespace skylanders {

void SubmitSpeakerPcm(std::span<const int16_t> pcm) {
  g_speaker_pcm_tap.store(true);
  if (portal::SoftwarePortal* software = g_software_portal.load()) software->WriteAudio(pcm);
}

std::string FigureSaveError() {
  std::lock_guard<std::mutex> lock(g_save_error_mutex);
  return g_save_error;
}

void RegisterPortalOverlay(rex::ui::ImGuiDrawer* drawer) {
  // Never freed, like the portals: destroying it during static destruction would touch a drawer
  // that is already gone.
  new SaveErrorBanner(drawer);
  static std::unique_ptr<PortalOverlayDialog> overlay;  // UI thread only
  rex::ui::RegisterBind("bind_portal_overlay", "F6", "Toggle the portal figure picker", [drawer] {
    if (overlay) {
      overlay.reset();
    } else {
      overlay = std::make_unique<PortalOverlayDialog>(drawer);
    }
  });
}

}  // namespace skylanders
