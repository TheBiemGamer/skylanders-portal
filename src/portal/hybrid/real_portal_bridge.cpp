#include "portal/hybrid/real_portal_bridge.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <initializer_list>
#include <system_error>

#include "portal/audio.h"
#include "portal/figure_catalog.h"
#include "portal/figure_file.h"
#include "portal_rex/utf8_path.h"

namespace skylanders::portal {

namespace {

// How long the real portal gets to answer a block read or write before it is asked again.
constexpr auto kReplyTimeout = std::chrono::milliseconds(250);
// Speaker switches in a row a portal that answered one before may leave unanswered before it counts as speakerless.
constexpr int kSpeakerMissesAllowed = 3;
// A block write, refused or unanswered, is tried this often (Options::write_retry_pause apart) before
// the block is given up (it stays in the backup file). Three tries in a row were all used up within
// a moment of an older portal not taking writes (the owner's test 2026-11-12).
constexpr int kWriteAttempts = 6;
// A block read, refused or unanswered, is tried this often (Options::read_retry_pause apart) before
// the figure is given up: a figure just put on, or one not lying flat, can't be read for a moment.
// With 3 quick tries a figure put back after a swap was given up at once and then ignored until it
// was lifted off and put on again (TrapTeamRecomp #22, an Xbox 360 portal).
constexpr int kReadAttempts = 12;
// A toy's copy goes onto the emulated portal once this many of its blocks are read (0 to 7: its
// identity and the first sector), so a toy that only touched the portal for a moment, or bounced back
// on, isn't shown to the game (TheBiemGamer's number, from his portal, Core of Light #62).
constexpr int kEarlyBlocks = 8;
// The light: at most this often.
constexpr auto kLightInterval = std::chrono::milliseconds(100);
// Options::trap_light_like_wiiu: how long the trap light keeps a copied side light after the game's last step. The
// Xbox 360 game's summon and talk flashes are four or five steps 50 ms apart, then the side lights go back to their
// slow fades (Core of Light #153, a player's log); two seconds come close to a villain's line on the Wii U.
constexpr auto kTrapFlash = std::chrono::milliseconds(2000);
// The Wii U's trap light fades in when the villain starts talking and out in a pause between its lines (a player's
// clips of his Wii U, Core of Light #153, 2026-12-03): up over kTrapFadeIn at a flash after a dark spell, down over
// kTrapFadeOut once kTrapFlash has passed since the last step. The portal gets the light at most every kLightInterval,
// so these are a few steps each.
constexpr auto kTrapFadeIn = std::chrono::milliseconds(200);
constexpr auto kTrapFadeOut = std::chrono::milliseconds(600);
// OnVoice: how long the trap light stays full after the voice's last audible piece, before kTrapFadeOut. Short: the
// Wii U's light goes down in the pauses between a villain's lines, and the voice says exactly when it talks. 300 ms,
// not 500: the player with the Wii U wants the fade as soon as the talking ends (Core of Light #153, 2026-12-04).
constexpr auto kVoiceHold = std::chrono::milliseconds(300);
// While the voice was heard this recently, the game's side light steps (which come along with a line) hold the trap
// light only kVoiceHold instead of kTrapFlash: the voice decides when it goes down. Before, a line with both kept the
// light up to two seconds after the villain had finished (the same player, 2026-12-04).
constexpr auto kVoiceLeads = std::chrono::seconds(3);
// The trap light's key in lights_: command L, side byte 1.
constexpr uint16_t kTrapKey = uint16_t('L' << 8) | 1;
// The lights as the game sets them (OnLight), each light (command and side) on its own: at most one line per
// kLightLogStep for its value changes (going on or off always gets one), kTrapLightLines for the trap light (half a
// minute of a pulse) and kOtherLightLines for each other light, so a busy side light or fade can neither use up the
// trap light's lines nor hold back its steps (2026-12-01 review).
constexpr int kTrapLightLines = 600;
constexpr int kOtherLightLines = 200;
constexpr auto kLightLogStep = std::chrono::milliseconds(50);
// Reports handled per step: the real portal queues a status report every few milliseconds.
constexpr int kReportsPerStep = 16;

Report Make(std::initializer_list<uint8_t> bytes) {
  Report r{};
  std::copy(bytes.begin(), bytes.end(), r.begin());
  return r;
}

// Blocks the game may change on the real figure: not the tag's identity (0, 1) and not a sector
// trailer (every fourth block, the keys and access bits).
bool Writable(int block) { return block > 1 && block % 4 != 3; }

std::string Hex(uint32_t value) {
  char text[16];
  std::snprintf(text, sizeof(text), "%08X", value);
  return text;
}

}  // namespace

RealPortalBridge::RealPortalBridge(SoftwarePortal* emulated, Options options)
    : emulated_(emulated), options_(std::move(options)) {
  copy_slot_.fill(-1);
}

uint32_t RealPortalBridge::UidOf(const FigureData& data) {
  return uint32_t(data[0]) | (uint32_t(data[1]) << 8) | (uint32_t(data[2]) << 16) |
         (uint32_t(data[3]) << 24);
}

void RealPortalBridge::Log(const std::string& text) const {
  if (options_.log) options_.log(text);
}

void RealPortalBridge::DropPending() {
  pending_.reset();
  std::lock_guard lock(mu_);
  for (PendingWrite& w : writes_) w.in_flight = false;
}

std::deque<RealPortalBridge::PendingWrite>::iterator RealPortalBridge::InFlightWrite() {
  return std::find_if(writes_.begin(), writes_.end(),
                      [](const PendingWrite& w) { return w.in_flight; });
}

void RealPortalBridge::WriteMissed(std::deque<PendingWrite>::iterator it,
                                   const std::string& given_up) {
  it->in_flight = false;
  const int slot = it->real_slot;
  const int block = it->block;
  if (std::any_of(std::next(it), writes_.end(), [&](const PendingWrite& w) {
        return w.real_slot == slot && w.block == block;
      })) {
    writes_.erase(it);  // the game wrote the block again meanwhile: only that version goes out
    return;
  }
  if (++it->attempts >= kWriteAttempts) {
    Log(given_up);
    writes_.erase(it);
    return;
  }
  it->retry_at = Clock::now() + options_.write_retry_pause;
}

// Ready first; activate once the ready is answered (Handle): a portal just plugged in can miss an A
// sent right after the R (Core of Light #62, TheBiemGamer), and then stays switched off.
void RealPortalBridge::SetUpPortal() {
  DropPending();
  wake_ = Wake::kReady;
  last_alive_ = Clock::now();
  real_->Write(Make({'R'}));
}

void RealPortalBridge::Step(PortalDevice* real) {
  if (real != real_) {
    for (int slot = 0; slot < kMaxFigures; ++slot) {
      if (slots_[slot].phase != RealSlot::Phase::kEmpty) Gone(slot, "the real portal went away");
    }
    real_ = real;
    DropPending();
    // Another portal (or none): whether it has a speaker is asked again.
    real_speaker_.store(false);
    speaker_known_ = -1;
    speaker_misses_ = 0;
    {
      std::lock_guard lock(mu_);
      if (speaker_switch_) speaker_switch_due_ = true;
    }
    if (real_) {
      // Ready, then activate: the portal then reports its figures, each as "added".
      restart_logged_ = false;
      SetUpPortal();
      Log("Hybrid portal: real portal connected");
    }
  }
  if (!real_) return;
  for (int i = 0; i < kReportsPerStep; ++i) {
    const Report report = real_->Read();
    if (report[0] == 0) break;
    Handle(report);
  }
  // No sign of an active portal for a while (it answered R but missed A, or lost power): set it up
  // again. A busy portal sends no status while it answers block reads, so those replies count too.
  if (Clock::now() - last_alive_ > options_.restart_after) {
    if (!restart_logged_) {
      Log("Hybrid portal: the real portal isn't switched on; setting it up again");
      restart_logged_ = true;
    }
    SetUpPortal();
    return;
  }
  if (pending_ && Clock::now() - pending_->sent > kReplyTimeout) {
    const Command timed_out = *pending_;
    pending_.reset();
    if (timed_out.cmd == 'Q') {
      const RealSlot::Phase phase = slots_[timed_out.slot].phase;
      if (phase == RealSlot::Phase::kReading || phase == RealSlot::Phase::kLoading) {
        ReadMissed(timed_out.slot, "no answer");
      }
    } else if (timed_out.cmd == 'W') {
      std::lock_guard lock(mu_);
      if (const auto it = InFlightWrite(); it != writes_.end()) {
        WriteMissed(it, "Hybrid portal: block " + std::to_string(it->block) +
                            " could not be written to the real figure; it is in the backup file");
      }
    } else if (timed_out.cmd == 'M') {
      // A portal from before Trap Team doesn't know the command: no speaker. One that answered it before keeps its
      // speaker and gets the switch again: a busy Trap Team portal misses an answer now and then (Core of Light #153,
      // 2026-12-05: about one switch in four, no reconnect), and each miss sent the game's speaker sound to the PC
      // until the next answer. The switch itself may be what got lost, so it goes out again; after
      // kSpeakerMissesAllowed in a row the portal has no speaker after all. Another portal, or the same one plugged in
      // again, is asked anew (above).
      if (speaker_known_ == 1 && ++speaker_misses_ < kSpeakerMissesAllowed) {
        if (speaker_misses_ == 1) {
          Log("Hybrid portal: the real portal missed an answer to the speaker switch; sending it again");
        }
        std::lock_guard lock(mu_);
        if (speaker_switch_) speaker_switch_due_ = true;
      } else {
        speaker_misses_ = 0;
        NoteSpeaker(false, "didn't answer the speaker switch");
      }
    }
  }
  TrackCopies();
  for (int slot = 0; slot < kMaxFigures; ++slot) {
    if (slots_[slot].phase == RealSlot::Phase::kFinishing) Finish(slot);
  }
  if (!pending_) SendNext();
}

void RealPortalBridge::Handle(const Report& report) {
  switch (report[0]) {
    case 0x52:  // ready answered: now activate
      last_alive_ = Clock::now();
      if (wake_ == Wake::kReady) {
        wake_ = Wake::kActivate;
        real_->Write(Make({'A', 0x01}));
      }
      break;
    case 0x41:  // activate answered: the portal is on; its lights and the speaker switch again
      last_alive_ = Clock::now();
      if (wake_ == Wake::kActivate && report[1] != 0) {
        wake_ = Wake::kActive;
        std::lock_guard lock(mu_);
        for (auto& [key, light] : lights_) light.second = true;
        if (speaker_switch_) speaker_switch_due_ = true;
      }
      break;
    case 0x4D: {  // speaker switch answered: 4D, its argument, the audio version
      last_alive_ = Clock::now();
      if (!pending_ || pending_->cmd != 'M') break;
      pending_.reset();
      speaker_misses_ = 0;
      // Any answer to the speaker switch means a portal with a speaker. kAudioCapableVersion (01 19) is what the
      // emulated portal answers; real Trap Team portals answer without it: the Xbox 360 one 4D 01 00 00 switched on
      // and 4D 00 00 00 off (TrapTeamRecomp #22, 2026-11-14), a Wii/PS3 Trap Team portal 4D 01 00 00 too (Core of
      // Light #137, 2026-11-23: its sound went to the PC in Automatic). Portals from before Trap Team don't know the
      // command and don't answer it (the timeout above: "didn't answer the speaker switch"). SuperChargers and
      // Imaginators portals (no speaker) haven't been seen answering it yet: the bytes stay in the log for that case.
      const bool xbox = real_->IsXbox360Portal();
      char answer[80];
      std::snprintf(answer, sizeof(answer), "has a speaker (%sanswered %02X %02X %02X %02X)",
                    xbox ? "an Xbox 360 portal, " : "", report[0], report[1], report[2], report[3]);
      NoteSpeaker(true, answer);
      break;
    }
    case 0x53:
      // Until A is answered a status may be a stale one from a portal still on from an earlier run;
      // reading on it, the portal refused and the figure waited until it was lifted (#62).
      if (wake_ != Wake::kActive) break;
      if (report[6] != 0) last_alive_ = Clock::now();
      HandleStatus(report);
      break;
    case 0x51: {  // a block read: 51, slot | 10 if a figure is there, block, 16 bytes
      last_alive_ = Clock::now();
      if (!pending_ || pending_->cmd != 'Q') break;
      const int slot = report[1] & 0x0F;
      const int block = report[2];
      if (slot != pending_->slot || block != pending_->block) break;
      pending_.reset();
      RealSlot& s = slots_[slot];
      if (s.phase != RealSlot::Phase::kReading && s.phase != RealSlot::Phase::kLoading) break;
      if (block >= int(kBlockCount) || s.read.test(size_t(block))) break;
      if (!(report[1] & 0x10)) {
        ReadMissed(slot, "the portal couldn't read it");
        break;
      }
      std::copy_n(report.begin() + 3, kBlockSize, s.data.begin() + block * kBlockSize);
      s.read.set(size_t(block));
      s.attempts = 0;
      if (s.phase == RealSlot::Phase::kReading) {
        bool early = true;
        for (int b = 0; b < kEarlyBlocks; ++b) early = early && s.read.test(size_t(b));
        if (early) Place(slot);
      } else {
        Fill(slot, block);
      }
      if (s.phase == RealSlot::Phase::kLoading && s.read.all()) {
        s.phase = RealSlot::Phase::kFinishing;
        Finish(slot);
      }
      break;
    }
    case 0x57: {  // a block write: 57, slot | 10 if it was written, block
      last_alive_ = Clock::now();
      if (!pending_ || pending_->cmd != 'W') break;
      const int slot = report[1] & 0x0F;
      const int block = report[2];
      if (slot != pending_->slot || block != pending_->block) break;
      pending_.reset();
      std::lock_guard lock(mu_);
      const auto it = InFlightWrite();
      if (it == writes_.end() || it->real_slot != slot || it->block != block) break;
      if (report[1] & 0x10) {
        writes_.erase(it);
      } else {
        WriteMissed(it, "Hybrid portal: the real portal refused block " + std::to_string(block) +
                            "; it is in the backup file");
      }
      break;
    }
    default:
      break;  // ready / activate replies and anything else
  }
}

void RealPortalBridge::HandleStatus(const Report& report) {
  const uint32_t states = uint32_t(report[1]) | (uint32_t(report[2]) << 8) |
                          (uint32_t(report[3]) << 16) | (uint32_t(report[4]) << 24);
  for (int slot = 0; slot < kMaxFigures; ++slot) {
    const uint32_t state = (states >> (2 * slot)) & 0x03;
    const bool present = state == 0x01 || state == 0x03;  // ready or added; 2 is "removing"
    RealSlot& s = slots_[slot];
    if (present && s.phase == RealSlot::Phase::kEmpty) {
      s = RealSlot{};
      s.phase = RealSlot::Phase::kReading;
      s.seen = Clock::now();
    } else if (!present && s.phase != RealSlot::Phase::kEmpty) {
      Gone(slot, "lifted off the real portal");
    }
  }
}

void RealPortalBridge::SendNext() {
  if (wake_ != Wake::kActive) return;  // nothing goes out before the portal is on
  const Clock::time_point now = Clock::now();
  const auto read = [&](int slot, int block) {
    pending_ = Command{'Q', slot, block, now};
    slots_[slot].reading = block;
    real_->Write(Make({'Q', uint8_t(slot), uint8_t(block)}));
  };
  // A block the game waits for comes first: its reply holds up everything the game asks.
  for (int slot = 0; slot < kMaxFigures; ++slot) {
    const RealSlot& s = slots_[slot];
    if (s.phase != RealSlot::Phase::kLoading || now < s.retry_at) continue;
    const int copy = CopyOf(slot);
    if (copy < 0) continue;
    if (const std::optional<int> wanted = emulated_->WantedBlock(copy);
        wanted && *wanted >= 0 && *wanted < int(kBlockCount) && !s.read.test(size_t(*wanted))) {
      read(slot, *wanted);
      return;
    }
  }
  // Writes next, so the real figure keeps up with the game; then figures still being read. The
  // write goes out after the lock is released: the game's thread takes it for OnEmulatedWrite.
  std::optional<Report> write;
  {
    std::lock_guard lock(mu_);
    while (!writes_.empty() && !mirrored_[writes_.front().real_slot]) writes_.pop_front();
    // Each figure's writes go out in their order (a toy's save is several blocks). One waiting out
    // its pause after a refusal holds up only the writes of its own figure; the other figures',
    // reads and lights go on meanwhile.
    std::array<bool, kMaxFigures> held{};
    for (PendingWrite& w : writes_) {
      if (held[size_t(w.real_slot)]) continue;
      held[size_t(w.real_slot)] = true;
      if (!mirrored_[size_t(w.real_slot)] || now < w.retry_at) continue;
      write = Make({'W', uint8_t(w.real_slot), uint8_t(w.block)});
      std::copy(w.bytes.begin(), w.bytes.end(), write->begin() + 3);
      w.in_flight = true;
      pending_ = Command{'W', w.real_slot, w.block, Clock::now()};
      break;
    }
  }
  if (write) {
    real_->Write(*write);
    return;
  }
  // The game's lights before the reads, at most one per kLightInterval: they used to wait until no
  // figure was being read, so a trap's light, which Trap Team pulses while it reads the trap, stayed
  // as it was for the 10 s of a whole read and then jumped to the last state (Core of Light #153).
  // A light has no answer, so the next read follows right after it.
  std::optional<Report> light;
  {
    std::lock_guard lock(mu_);
    light = TakeLight(now);
  }
  if (light) {
    last_light_ = now;
    real_->Write(*light);  // no reply
    return;
  }
  // A figure just put on gets its first blocks before the rest of the ones the game already has:
  // a swapper's second half (or a second figure) reaches the game after its kEarlyBlocks, not once
  // the first figure is whole (SwapForceRecomp #42: about 9 s per half with a Trap Team portal).
  for (const RealSlot::Phase phase : {RealSlot::Phase::kReading, RealSlot::Phase::kLoading}) {
    for (int slot = 0; slot < kMaxFigures; ++slot) {
      const RealSlot& s = slots_[slot];
      if (s.phase != phase || now < s.retry_at) continue;
      const int block = NextBlock(slot);
      if (block < 0) continue;
      read(slot, block);
      return;
    }
  }
  // The game's speaker switch, answered with whether the portal has a speaker.
  std::optional<Report> speaker;
  {
    std::lock_guard lock(mu_);
    if (speaker_switch_due_ && speaker_switch_) {
      speaker = speaker_switch_;
      speaker_switch_due_ = false;
    }
  }
  if (speaker) {
    pending_ = Command{'M', -1, 0, now};
    real_->Write(*speaker);
  }
}

std::optional<Report> RealPortalBridge::TakeLight(Clock::time_point now) {
  // Options::trap_light_like_wiiu: a copied flash on the trap light that has run its time goes dark
  // again; the setting turned off while the game runs puts back the game's own trap light.
  const bool wiiu = options_.trap_light_like_wiiu && options_.trap_light_like_wiiu();
  if (!wiiu && trap_overridden_) {
    trap_overridden_ = false;
    trap_flash_until_.reset();
    trap_lit_since_.reset();
    if (game_trap_) lights_[kTrapKey] = {*game_trap_, true};
  }
  // Turned on while the game runs with a trap read (its trap light lit white): dark now, not only at the game's next
  // trap light command, which comes when the trap goes out (2026-12-03 review).
  if (wiiu && !trap_overridden_ && game_trap_ && ((*game_trap_)[2] || (*game_trap_)[3] || (*game_trap_)[4])) {
    trap_overridden_ = true;
    Report dark = *game_trap_;
    dark[2] = dark[3] = dark[4] = 0;
    lights_[kTrapKey] = {dark, true};
  }
  if (trap_flash_until_) {
    // The flash's brightness now: up over kTrapFadeIn, full until trap_flash_until_, down over kTrapFadeOut, then dark
    // and done. Only a changed value is due again.
    const Clock::time_point since = trap_lit_since_ ? *trap_lit_since_ : now - kTrapFadeIn;
    const auto ms = [](Clock::duration d) { return double(std::chrono::duration_cast<std::chrono::milliseconds>(d).count()); };
    double level = 1.0;
    if (now < since + kTrapFadeIn) {
      level = std::max(0.0, ms(now - since)) / ms(kTrapFadeIn);
    } else if (now >= *trap_flash_until_) {
      level = 1.0 - ms(now - *trap_flash_until_) / ms(kTrapFadeOut);
    }
    const uint8_t value = level <= 0.0 ? 0 : level >= 1.0 ? 0xFF : uint8_t(level * 255.0 + 0.5);
    if (level <= 0.0 && now >= *trap_flash_until_) {
      trap_flash_until_.reset();
      trap_lit_since_.reset();
    }
    Report light{};
    light[0] = 'L';
    light[1] = 1;
    light[2] = light[3] = light[4] = value;
    auto& held = lights_[kTrapKey];
    if (held.first[0] != 'L' || held.first[2] != value || held.first[3] != value || held.first[4] != value) {
      held = {light, true};
    }
  }
  if (now - last_light_ < kLightInterval) return std::nullopt;
  // The first light due after the one sent last, else the first due one from the start.
  auto due = lights_.end();
  for (auto it = lights_.upper_bound(last_light_key_); it != lights_.end(); ++it) {
    if (it->second.second) {
      due = it;
      break;
    }
  }
  if (due == lights_.end()) {
    for (auto it = lights_.begin(); it != lights_.end(); ++it) {
      if (it->second.second) {
        due = it;
        break;
      }
    }
  }
  if (due == lights_.end()) return std::nullopt;
  due->second.second = false;
  last_light_key_ = due->first;
  return due->second.first;
}

int RealPortalBridge::NextBlock(int real_slot) const {
  const RealSlot& s = slots_[real_slot];
  for (int block = 0; block < int(kBlockCount); ++block) {
    if (!s.read.test(size_t(block))) return block;
  }
  return -1;
}

int RealPortalBridge::CopyOf(int real_slot) const {
  std::lock_guard lock(mu_);
  return copy_slot_[real_slot];
}

void RealPortalBridge::Place(int real_slot) {
  RealSlot& s = slots_[real_slot];
  s.uid = UidOf(s.data);
  const SkylanderInfo* sky = FindSkylander(ReadFigureId(s.data), ReadFigureVariant(s.data));
  s.name = sky ? std::string(sky->name) : std::string("Unknown figure");
  if (!options_.backup_dir.empty()) {
    std::error_code ec;
    std::filesystem::create_directories(options_.backup_dir, ec);
    s.source = options_.backup_dir / (s.name + " " + Hex(s.uid) + ".dump");
    const std::filesystem::path plain_source = s.source;
    // A Spyro's Adventure chase toy holds its base figure's data, so it comes in under the base's name. Its copy
    // renamed to the chase name with the same uid ("Red Drill Sergeant 44332211.dump", Core of Light #219) says
    // which toy it is: that copy and that name from then on. Exactly "<chase name> <uid>" in any case (a " (2)"
    // copy is not the toy's own); the toy's own id and variant, as the menu asks; only for a chase twin's base.
    const uint16_t id = ReadFigureId(s.data), variant = ReadFigureVariant(s.data);
    const auto twins = ChaseTwins();
    if (std::any_of(twins.begin(), twins.end(), [&](const SkylanderInfo& t) { return t.id == id && t.variant == variant; })) {
      const std::string uid = Hex(s.uid);
      auto own_uid = [&](const std::string& stem) {
        return stem.size() > 9 && stem[stem.size() - 9] == ' ' &&
               std::equal(uid.begin(), uid.end(), stem.end() - 8, [](char a, char b) {
                 return std::toupper(static_cast<unsigned char>(a)) == std::toupper(static_cast<unsigned char>(b));
               });
      };
      std::vector<std::filesystem::path> found;
      std::error_code list_ec;
      for (std::filesystem::directory_iterator it(options_.backup_dir, list_ec), end; !list_ec && it != end;
           it.increment(list_ec)) {
        const std::filesystem::path& file = it->path();
        std::error_code type_ec;
        if (file.extension() != ".dump" || !it->is_regular_file(type_ec)) continue;
        const std::u8string stem8 = file.stem().u8string();
        if (own_uid(std::string(stem8.begin(), stem8.end())) && IsMadeChaseTwin(ChaseTwinOfFile(file, id, variant))) {
          found.push_back(file);
        }
      }
      if (!found.empty()) {
        // Two chase names for one toy (the player's mistake): the first by name, the same each time.
        std::sort(found.begin(), found.end());
        s.source = found.front();
        s.name = std::string(ChaseTwinOfFile(s.source, id, variant)->name);
        if (found.size() > 1) {
          Log("Hybrid portal: " + std::to_string(found.size()) + " chase copies carry this toy's number; " + s.name +
              "'s is used");
        }
      }
    }
    // Its backup file already on the emulated portal through the menu (it lists that folder): the
    // toy would take over that slot and the game's writes from another state would go onto it
    // (#62). Left out, before the file in use is renamed or saved over. With a chase copy, the toy's
    // plain-named copy counts too (copied instead of renamed, it's still this toy's).
    auto is_this_toys = [&](const std::filesystem::path& in_use) {
      std::error_code same_ec;
      return in_use == s.source || std::filesystem::equivalent(in_use, s.source, same_ec) ||
             (plain_source != s.source &&
              (in_use == plain_source || std::filesystem::equivalent(in_use, plain_source, same_ec)));
    };
    for (int slot = 0; slot < kMaxFigures; ++slot) {
      const std::optional<std::filesystem::path> in_use = emulated_->Source(slot);
      if (in_use && is_this_toys(*in_use)) {
        s.phase = RealSlot::Phase::kFailed;
        s.source.clear();
        Log("Hybrid portal: " + s.name + "'s backup file is on the portal through the menu; the toy is "
            "left out until that is taken off and the toy put on again");
        if (options_.on_backup_in_use) options_.on_backup_in_use(s.name);
        return;
      }
    }
  }
  // Copies fill the emulated portal from the top, the portal menu from the bottom.
  int target = -1;
  for (int slot = kMaxFigures - 1; slot >= 0; --slot) {
    if (!emulated_->HasFigure(slot)) {
      target = slot;
      break;
    }
  }
  // Loading: the blocks still to come are read while the game reads the copy. The backup file is
  // written once the copy is whole (Finish); the source marks the file as in use meanwhile.
  if (target < 0 ||
      !emulated_->PlaceLoadingFigure(target, s.data, s.read,
                                     s.source.empty() ? std::nullopt
                                                      : std::optional<std::filesystem::path>(s.source))) {
    s.phase = RealSlot::Phase::kFailed;
    s.source.clear();
    Log("Hybrid portal: the emulated portal is full; " + s.name + " is left out");
    return;
  }
  s.phase = RealSlot::Phase::kLoading;
  {
    std::lock_guard lock(mu_);
    copy_slot_[real_slot] = target;
    written_[real_slot] = s.data;  // the blocks not read yet are zero on both sides
    uid_[real_slot] = s.uid;
    mirrored_[real_slot] = true;   // the game's writes go to the toy from now on
  }
  Log("Hybrid portal: " + s.name + " from real slot " + std::to_string(real_slot) +
      " is in emulated slot " + std::to_string(target));
  if (options_.on_arrived) options_.on_arrived(target);
}

void RealPortalBridge::Fill(int real_slot, int block) {
  RealSlot& s = slots_[real_slot];
  const int copy = CopyOf(real_slot);
  const std::span<const uint8_t> bytes(s.data.data() + size_t(block) * kBlockSize, kBlockSize);
  if (copy < 0 || !emulated_->FillBlock(copy, block, bytes)) return;  // the game's own version stays
  std::lock_guard lock(mu_);
  std::copy(bytes.begin(), bytes.end(), written_[real_slot].begin() + size_t(block) * kBlockSize);
}

void RealPortalBridge::Finish(int real_slot) {
  RealSlot& s = slots_[real_slot];
  // A backup with other data than the toy's (played from the portal menu meanwhile, or an older
  // state) is kept under another name rather than overwritten. Once, before the copy is saved there.
  if (!s.source.empty() && !s.backup_checked) {
    s.backup_checked = true;
    std::error_code ec;
    if (std::filesystem::exists(s.source, ec)) {
      const std::optional<FigureData> old = LoadFigureFile(s.source);
      if (!old || *old != s.data) {
        const std::filesystem::path kept =
            UniqueFigurePath(options_.backup_dir, s.name + " " + Hex(s.uid) + " before");
        std::filesystem::rename(s.source, kept, ec);
        Log("Hybrid portal: the backup of " + s.name + " had other data; kept as " +
            Utf8Path(kept.filename()));
      }
    }
  }
  const auto done = [&] {
    s.phase = RealSlot::Phase::kMirrored;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - s.seen).count();
    Log("Hybrid portal: " + s.name + " read whole in " + std::to_string(ms) + " ms");
  };
  const int copy = CopyOf(real_slot);
  if (copy < 0 || !emulated_->IsLoading(copy)) {
    // The copy isn't on the emulated portal (taken off meanwhile): the backup gets the toy as read.
    if (!s.source.empty() && !SaveFigureFileAtomic(s.source, s.data)) {
      Log("Hybrid portal: could not save the backup of " + s.name);
    }
    return done();
  }
  // The copy as it is now (with the game's writes) into the backup file, then the copy is whole;
  // a write that came in between makes FinishLoading refuse, and the newer state is saved.
  for (int attempt = 0; attempt < 3; ++attempt) {
    const std::optional<FigureData> now = emulated_->Figure(copy);
    if (!now) return done();
    if (!s.source.empty() && !SaveFigureFileAtomic(s.source, *now)) {
      Log("Hybrid portal: could not save the backup of " + s.name);
    }
    if (emulated_->FinishLoading(copy, *now)) return done();
  }
  // The game kept writing: again on the next step (kFinishing).
}

void RealPortalBridge::DropCopy(int real_slot) {
  RealSlot& s = slots_[real_slot];
  int copy = -1;
  {
    std::lock_guard lock(mu_);
    copy = copy_slot_[real_slot];
    copy_slot_[real_slot] = -1;
    mirrored_[real_slot] = false;
    uid_[real_slot] = 0;
    writes_.erase(std::remove_if(writes_.begin(), writes_.end(),
                                 [&](const PendingWrite& w) { return w.real_slot == real_slot; }),
                  writes_.end());
  }
  if (copy >= 0 && emulated_->IsLoading(copy) &&
      (s.source.empty() || emulated_->Source(copy) == s.source)) {
    emulated_->RemoveFigure(copy);
  }
}

void RealPortalBridge::ReadMissed(int real_slot, const char* why) {
  RealSlot& s = slots_[real_slot];
  s.retry_at = Clock::now() + options_.read_retry_pause;
  if (++s.attempts < kReadAttempts) return;
  // Given up: a loading copy can't become whole, so it goes (the game sees the toy lifted).
  if (s.phase == RealSlot::Phase::kLoading) DropCopy(real_slot);
  s.phase = RealSlot::Phase::kFailed;
  Log("Hybrid portal: could not read the figure in real slot " + std::to_string(real_slot) +
      " (block " + std::to_string(s.reading) + ", " + why + "); lift it off and put it back");
}

void RealPortalBridge::Gone(int real_slot, const char* why) {
  RealSlot& s = slots_[real_slot];
  size_t dropped = 0;
  int copy = -1;
  {
    std::lock_guard lock(mu_);
    copy = copy_slot_[real_slot];
    const auto before = writes_.size();
    writes_.erase(std::remove_if(writes_.begin(), writes_.end(),
                                 [&](const PendingWrite& w) { return w.real_slot == real_slot; }),
                  writes_.end());
    dropped = before - writes_.size();
    copy_slot_[real_slot] = -1;
    mirrored_[real_slot] = false;
    uid_[real_slot] = 0;
  }
  if (pending_ && pending_->cmd != 'M' && pending_->slot == real_slot) pending_.reset();
  // Only the copy itself: the portal menu may have put another figure into that slot meanwhile.
  // A loading copy without a backup file has no source to check: it is the bridge's own until whole.
  if (copy >= 0 && ((!s.source.empty() && emulated_->Source(copy) == s.source) ||
                    (s.source.empty() && s.phase == RealSlot::Phase::kLoading && emulated_->IsLoading(copy)))) {
    emulated_->RemoveFigure(copy);
  }
  if (s.phase == RealSlot::Phase::kMirrored || s.phase == RealSlot::Phase::kLoading ||
      s.phase == RealSlot::Phase::kFinishing) {
    Log(std::string("Hybrid portal: real slot ") + std::to_string(real_slot) + " " + why +
        (dropped ? "; " + std::to_string(dropped) + " blocks not written, they are in the backup"
                 : std::string()));
  }
  s = RealSlot{};
}

int RealPortalBridge::FindCopy(const std::filesystem::path& source) const {
  if (source.empty()) return -1;
  for (int slot = 0; slot < kMaxFigures; ++slot) {
    if (emulated_->Source(slot) == source) return slot;
  }
  return -1;
}

// The portal menu lifts a player's figure when it opens and may put it back elsewhere; follow the
// copy by its source path.
void RealPortalBridge::TrackCopies() {
  for (int slot = 0; slot < kMaxFigures; ++slot) {
    const RealSlot& s = slots_[slot];
    if (s.phase != RealSlot::Phase::kMirrored && s.phase != RealSlot::Phase::kLoading &&
        s.phase != RealSlot::Phase::kFinishing) {
      continue;
    }
    if (s.source.empty()) continue;  // without backup files the copy stays where it was put
    const int copy = FindCopy(s.source);
    std::lock_guard lock(mu_);
    copy_slot_[slot] = copy;
  }
}

void RealPortalBridge::OnEmulatedWrite(int emulated_slot, const FigureData& data) {
  std::lock_guard lock(mu_);
  for (int slot = 0; slot < kMaxFigures; ++slot) {
    if (!mirrored_[slot] || copy_slot_[slot] != emulated_slot) continue;
    for (int block = 0; block < int(kBlockCount); ++block) {
      if (!Writable(block)) continue;
      const auto begin = data.begin() + block * kBlockSize;
      const auto old_begin = written_[slot].begin() + block * kBlockSize;
      if (std::equal(begin, begin + kBlockSize, old_begin)) continue;
      PendingWrite w;
      w.real_slot = slot;
      w.block = block;
      std::copy_n(begin, kBlockSize, w.bytes.begin());
      // A block queued again replaces its older version that hasn't gone out yet, also one waiting
      // out its pause after a refusal; one sent and not answered yet stays, the new one goes behind.
      auto queued = std::find_if(writes_.begin(), writes_.end(), [&](const PendingWrite& p) {
        return !p.in_flight && p.real_slot == slot && p.block == block;
      });
      if (queued != writes_.end()) {
        queued->bytes = w.bytes;
      } else {
        writes_.push_back(w);
      }
    }
    written_[slot] = data;
    return;
  }
}

void RealPortalBridge::OnSpeakerSwitch(const Report& report) {
  if (report[0] != 'M') return;
  std::lock_guard lock(mu_);
  speaker_switch_ = report;
  speaker_switch_due_ = true;
}

// Bridge thread: the real portal's speaker as its answer (or its silence) says, logged when it changes.
void RealPortalBridge::NoteSpeaker(bool speaker, const char* why) {
  real_speaker_.store(speaker);
  if (speaker_known_ == int(speaker)) return;
  speaker_known_ = int(speaker);
  Log(std::string("Hybrid portal: the real portal ") + why +
      (speaker ? "; the game's speaker sound goes there with portal_audio = auto" : ""));
}

void RealPortalBridge::OnLight(const Report& report) {
  if (report[0] != 'C' && report[0] != 'J' && report[0] != 'L') return;
  // C sets the whole portal; J (a side's colour with a fade) and L (the trap light) say which side.
  const uint16_t key = uint16_t(report[0] << 8) | (report[0] == 'C' ? 0 : report[1]);
  std::string line;
  {
    std::lock_guard lock(mu_);
    // The lights as the game sets them (Core of Light #153): every J (a side's colour with a fade)
    // and L (the trap light), any side. The portal gets only the newest value per turn, so a pulse
    // or a fade the game makes shows here, next to what the usb log says went out. The first look
    // logged L side 1 only and saw just on and off for the trap light, while a console pulses it:
    // a fade on another side would have stayed out of sight. Logged after the lock: the game's
    // thread waits on it.
    const auto old = lights_.find(key);
    const bool trap = report[0] == 'L' && report[1] == 1;
    LightLog* log = report[0] == 'C' ? nullptr : &light_log_[key];
    const int budget = trap ? kTrapLightLines : kOtherLightLines;
    if (log && log->lines < budget) {
      const auto lit = [](const Report& r) { return r[2] || r[3] || r[4]; };
      // The game's previous value of this light. For the trap light that is game_trap_: with portal_trap_light =
      // wiiu, lights_ holds what goes out (dark or a copied flash), and every lit command looked "switched" against
      // it, so the 50 ms pacing never held (2026-12-03 review).
      const Report* previous = nullptr;
      if (trap && game_trap_) {
        previous = &*game_trap_;
      } else if (old != lights_.end()) {
        previous = &old->second.first;
      }
      const bool seen = previous != nullptr;
      const bool same = seen && std::equal(report.begin(), report.begin() + 8, previous->begin());
      const bool switched = !seen || lit(report) != lit(*previous);
      const Clock::time_point now = Clock::now();
      if (!same && (switched || now - log->logged >= kLightLogStep)) {
        log->logged = now;
        ++log->lines;
        static constexpr char kHex[] = "0123456789abcdef";
        line = report[0] == 'J' ? "Hybrid portal: the game fades a light:"
               : trap           ? "Hybrid portal: the game sets the trap light:"
                                : "Hybrid portal: the game sets a side light:";
        for (int i = 0; i < 8; ++i) line += {' ', kHex[report[i] >> 4], kHex[report[i] & 0xF]};
        if (log->lines == budget) line += " (the last such line for this light)";
      }
    }
    // What the trap light holds before this command: a copied flash that hasn't gone out yet must
    // survive the game's own trap light below.
    std::optional<std::pair<Report, bool>> before;
    if (trap && old != lights_.end()) before = old->second;
    lights_[key] = {report, true};
    if (trap) game_trap_ = report;
    // The trap light like the Wii U / Xbox One (Options::trap_light_like_wiiu, Core of Light #153).
    if (report[0] == 'L' && options_.trap_light_like_wiiu && options_.trap_light_like_wiiu()) {
      trap_overridden_ = true;
      if (trap) {
        // The game's own trap light: full white once it has read a trap, off when the trap comes
        // out. Dark either way; a copied flash keeps showing until its time is over, but not past
        // the trap coming out.
        const bool lit = report[2] || report[3] || report[4];
        if (!lit) {
          trap_flash_until_.reset();
          trap_lit_since_.reset();
          voice_heard_.reset();  // the next trap's summon flash holds its own two seconds (code review 2026-12-05)
        }
        if (trap_flash_until_ && before) {
          lights_[key] = *before;
        } else {
          Report dark = report;
          dark[2] = dark[3] = dark[4] = 0;
          lights_[key] = {dark, true};
        }
      } else if (game_trap_ && ((*game_trap_)[2] || (*game_trap_)[3] || (*game_trap_)[4])) {
        // A side light the game sets while a trap sits in the portal (the summon and talk flashes
        // come as a few quick steps): the same colour on the trap light, for kTrapFlash after the
        // last step. Without a trap the trap light stays dark, as on the other consoles.
        // Full white: on the Wii U the trap light is white, lit only while the villain talks (the coloured trap
        // tints it), a player with both told us (Core of Light #153, 2026-12-03). Copying the side light's colour and
        // brightness looked "sometimes very dark, sometimes full bright": a flash is a ramp from dim to bright (02,
        // 34, 6d, ab, e1, 50 ms apart) and the light goes out at most every kLightInterval with the newest step. A
        // side light going off is no flash step: it leaves the trap light alone.
        // TakeLight turns it into the fade (in, full while the steps keep coming, out after a pause).
        if (report[2] || report[3] || report[4]) {
          const Clock::time_point now = Clock::now();
          const bool voice = voice_heard_ && now - *voice_heard_ < kVoiceLeads;
          TrapFlash(now, voice ? kVoiceHold : kTrapFlash);
        }
      }
    }
  }
  if (!line.empty()) Log(line);
}

void RealPortalBridge::TrapFlash(Clock::time_point now, Clock::duration hold, bool exact) {
  const bool flashing = trap_flash_until_ && now < *trap_flash_until_;
  const bool fading = trap_flash_until_ && !flashing && now < *trap_flash_until_ + kTrapFadeOut;
  if (!flashing && !fading) {
    trap_lit_since_ = now;  // from dark: fade in
  } else if (fading) {
    trap_lit_since_ = now - kTrapFadeIn;  // a new line during the fade out: full again
  }
  // Never shorter than a flash already running (a side light step holds longer than a piece of the voice), except for
  // the voice itself: a side light step's two seconds from just before the villain started end with his voice.
  if (exact || !trap_flash_until_ || *trap_flash_until_ < now + hold) trap_flash_until_ = now + hold;
}

void RealPortalBridge::OnVoice(bool audible) {
  if (!audible) return;  // a pause: the hold and the fade out run on by themselves (TakeLight)
  std::lock_guard lock(mu_);
  if (!options_.trap_light_like_wiiu || !options_.trap_light_like_wiiu()) return;
  // Only while a trap is read (the game's own trap light lit), as for the side light flashes: Kaos talking through
  // the portal without a trap leaves it dark, as on the other consoles.
  if (!game_trap_ || !((*game_trap_)[2] || (*game_trap_)[3] || (*game_trap_)[4])) return;
  const Clock::time_point now = Clock::now();
  voice_heard_ = now;
  TrapFlash(now, kVoiceHold, true);  // TakeLight turns it into the fade (and the game's own white into dark)
}

void RealPortalBridge::DropLights() {
  std::lock_guard lock(mu_);
  lights_.clear();
  // The Wii U trap light's state too: a flash still running would send a dark trap light after the lights went off.
  trap_flash_until_.reset();
  trap_lit_since_.reset();
  voice_heard_.reset();
  game_trap_.reset();
  trap_overridden_ = false;
}

std::vector<uint32_t> RealPortalBridge::RealUids() const {
  std::lock_guard lock(mu_);
  std::vector<uint32_t> uids;
  for (int slot = 0; slot < kMaxFigures; ++slot) {
    if (mirrored_[slot]) uids.push_back(uid_[slot]);
  }
  return uids;
}

bool RealPortalBridge::IsCopySlot(int emulated_slot) const {
  std::lock_guard lock(mu_);
  for (int slot = 0; slot < kMaxFigures; ++slot) {
    if (mirrored_[slot] && copy_slot_[slot] == emulated_slot) return true;
  }
  return false;
}

}  // namespace skylanders::portal
