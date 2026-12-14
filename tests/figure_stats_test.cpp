#include <array>
#include <cstring>

#include "portal/figure_catalog.h"
#include "portal/figure_crypto.h"
#include "portal/figure_file.h"
#include "portal/figure_stats.h"
#include "test_util.h"

using namespace skylanders::portal;

namespace {

using Area = std::array<uint8_t, 0x70>;

void Put16(uint8_t* p, uint16_t v) {
  p[0] = uint8_t(v);
  p[1] = uint8_t(v >> 8);
}

void Put32(uint8_t* p, uint32_t v) {
  for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i));
}

// Writes a save area as the game would: header CRC filled in, every block but the sector trailer
// encrypted with its own key.
void WriteArea(FigureData& d, uint8_t start, Area area) {
  FigureBlock header{};
  std::memcpy(header.data(), area.data(), kBlockSize);
  header[0x0E] = 0x05;
  header[0x0F] = 0x00;
  Put16(&area[0x0E], FigureCrc16(header.data(), header.size()));
  for (uint8_t i = 0; i < 7; ++i) {
    const uint8_t block = uint8_t(start + i);
    if ((block + 1) % 4 == 0) continue;
    FigureBlock plain{};
    std::memcpy(plain.data(), area.data() + i * kBlockSize, kBlockSize);
    const auto enc = EncryptFigureBlock(d, block, plain);
    CHECK(enc.has_value());
    if (!enc) return;
    std::memcpy(d.data() + size_t(block) * kBlockSize, enc->data(), kBlockSize);
  }
}

void WriteBlock(FigureData& d, uint8_t block, const FigureBlock& plain) {
  const auto enc = EncryptFigureBlock(d, block, plain);
  CHECK(enc.has_value());
  if (!enc) return;
  std::memcpy(d.data() + size_t(block) * kBlockSize, enc->data(), kBlockSize);
}

Area MakeArea(uint32_t xp, uint16_t gold, uint32_t play, uint8_t sequence) {
  Area a{};
  a[0x00] = uint8_t(xp);
  a[0x01] = uint8_t(xp >> 8);
  a[0x02] = uint8_t(xp >> 16);
  Put16(&a[0x03], gold);
  Put32(&a[0x05], play);
  a[0x09] = sequence;
  a[0x13] = 0x02;  // Xbox 360
  return a;
}

}  // namespace

int main() {
  // A figure with no save data at all (e.g. --portal_test_figure) has nothing to report.
  {
    FigureData d{};
    CHECK(!ParseFigureStats(d).has_value());
  }

  // A freshly created blank figure (real id/variant/CRC, but never played -- its save-data
  // region is still zero) also has no stats yet, not zeros presented as real data.
  {
    FigureData d = CreateBlankFigure(112, 0, {0x11, 0x22, 0x33, 0x44});
    CHECK(!ParseFigureStats(d).has_value());
  }

  // Its first save goes to the second area; the first stays empty and must not hide it.
  {
    FigureData d = CreateBlankFigure(30, 0, {0x01, 0x02, 0x03, 0x04});
    Area a = MakeArea(5614, 455, 3151, 1);
    a[0x10] = 0x08;  // one upgrade
    const char16_t nick[] = u"Chopper";
    for (size_t i = 0; nick[i]; ++i) Put16(&a[0x20 + 2 * i], uint16_t(nick[i]));
    a[0x50] = 49;
    a[0x51] = 11;
    a[0x52] = 18;
    a[0x53] = 10;
    Put16(&a[0x54], 2026);
    Put16(&a[0x5A], 7);
    WriteArea(d, 0x24, a);
    const auto stats = ParseFigureStats(d);
    REQUIRE_OR_RETURN(stats.has_value());
    CHECK(stats->xp == 5614);
    CHECK(stats->level == 4);  // 3800 <= 5614 < 6000
    CHECK(stats->level_xp == 3800);
    CHECK(stats->next_xp == 6000);
    CHECK(stats->gold == 455);
    CHECK(stats->play_seconds == 3151);
    CHECK(stats->nickname == "Chopper");
    CHECK(stats->hero_points == 7);
    CHECK(stats->platforms == 0x02);
    CHECK(UpgradeCount(*stats) == 1);
    CHECK(UpgradePath(*stats) == 0);
    REQUIRE_OR_RETURN(stats->last_played.has_value());
    CHECK(stats->last_played->year == 2026 && stats->last_played->month == 10 &&
          stats->last_played->day == 18 && stats->last_played->hour == 11 &&
          stats->last_played->minute == 49);
  }

  // Both areas written: the one whose sequence is one more is the newer, also across 255 -> 0.
  {
    const struct {
      uint8_t seq0, seq1;
      uint16_t want_gold;
    } cases[] = {{4, 5, 2}, {94, 93, 1}, {255, 0, 2}, {0, 255, 1}};
    for (const auto& c : cases) {
      FigureData d = CreateBlankFigure(7, 0, {0x09, 0x08, 0x07, 0x06});
      WriteArea(d, 0x08, MakeArea(100, 1, 10, c.seq0));
      WriteArea(d, 0x24, MakeArea(200, 2, 20, c.seq1));
      const auto stats = ParseFigureStats(d);
      REQUIRE_OR_RETURN(stats.has_value());
      CHECK(stats->gold == c.want_gold);
    }
  }

  // An area whose header CRC doesn't match is ignored even if its sequence says newer.
  {
    FigureData d = CreateBlankFigure(7, 0, {0x05, 0x05, 0x05, 0x05});
    WriteArea(d, 0x08, MakeArea(100, 1, 10, 4));
    WriteArea(d, 0x24, MakeArea(200, 2, 20, 5));
    d[0x24 * kBlockSize + 3] ^= 0xFF;  // corrupt the second header
    const auto stats = ParseFigureStats(d);
    REQUIRE_OR_RETURN(stats.has_value());
    CHECK(stats->gold == 1);
  }

  // Giants and Swap Force add their parts of the XP in the second pair of areas, counted only
  // with the flag at +0x16; the newest game's hat slot wins; path bits.
  {
    FigureData d = CreateBlankFigure(2008, 0, {0x0A, 0x0B, 0x0C, 0x0D});
    Area a = MakeArea(33000, 0, 0, 1);
    a[0x14] = 14;    // a Spyro's Adventure hat
    a[0x16] = 0x01;  // later games' XP counts
    Put16(&a[0x10], 0x03FD);  // first path, all upgrades
    WriteArea(d, 0x08, a);
    FigureBlock extra{};
    extra[0x02] = 1;
    Put16(&extra[0x03], 63500);
    Put32(&extra[0x08], 101000);
    extra[0x0C] = 22;  // a Swap Force hat
    WriteBlock(d, 0x11, extra);
    auto stats = ParseFigureStats(d);
    REQUIRE_OR_RETURN(stats.has_value());
    CHECK(stats->xp == 197500);
    CHECK(stats->level == 20);
    CHECK(stats->next_xp == 0);
    CHECK(stats->hat == 22);
    CHECK(UpgradePath(*stats) == 1);
    CHECK(UpgradeCount(*stats) == 8);  // 0x03FC: bits 2-9

    a[0x16] = 0x00;  // reset by an older game: only the first part counts
    WriteArea(d, 0x08, a);
    stats = ParseFigureStats(d);
    REQUIRE_OR_RETURN(stats.has_value());
    CHECK(stats->xp == 33000);
    CHECK(stats->level == 10);
  }

  // The upgrade bits as the game puts them together: Flags1's first ten, then Flags2's first four
  // (the Wow Pow or Sky-Chi, the other path's three). The element collection after them in both,
  // and the accolade rank in Flags2, are not upgrades.
  {
    FigureData d = CreateBlankFigure(30, 0, {0x21, 0x22, 0x23, 0x24});
    Area a = MakeArea(1000, 0, 0, 1);
    Put16(&a[0x10], 0x0C08);  // one basic upgrade, two elements collected
    WriteArea(d, 0x08, a);
    auto stats = ParseFigureStats(d);
    REQUIRE_OR_RETURN(stats.has_value());
    CHECK(stats->upgrades == 0x0008);
    CHECK(UpgradeCount(*stats) == 1);

    Put16(&a[0x10], 0x0FFD);  // the first path, everything on it, two elements collected
    WriteArea(d, 0x08, a);
    FigureBlock extra{};
    extra[0x02] = 1;
    Put16(&extra[0x06], 0x024F);  // Wow Pow, the second path's three; an element, an accolade rank
    WriteBlock(d, 0x11, extra);
    stats = ParseFigureStats(d);
    REQUIRE_OR_RETURN(stats.has_value());
    CHECK(stats->upgrades == 0x3FFD);
    CHECK(UpgradePath(*stats) == 1);
    CHECK(UpgradeCount(*stats) == 12);
  }

  // A vehicle's Flags2 bits are mods unlocked: they add no upgrade bits, and its upgrades stay the
  // u16 at +0x10 as before (Barrel Blaster).
  {
    FigureData d = CreateBlankFigure(3240, 0x4000, {0x51, 0x52, 0x53, 0x54});
    Area a = MakeArea(1000, 0, 0, 1);
    a[0x16] = 0x01;
    Put16(&a[0x10], 0x0805);
    WriteArea(d, 0x08, a);
    FigureBlock extra{};
    extra[0x02] = 1;
    Put16(&extra[0x06], 0x0003);
    WriteBlock(d, 0x11, extra);
    const auto stats = ParseFigureStats(d);
    REQUIRE_OR_RETURN(stats.has_value());
    CHECK(stats->upgrades == 0x0805);
    CHECK(stats->hat == 0);
  }

  // A chase vehicle is filed under "Chase Variants", and is a vehicle all the same: no hat, no
  // upgrade bits from Flags2 (Patina Shield Striker).
  {
    FigureData d = CreateBlankFigure(3235, 0x401E, {0x71, 0x72, 0x73, 0x74});
    Area a = MakeArea(1000, 0, 0, 1);
    a[0x16] = 0x01;
    Put16(&a[0x10], 0x0805);
    WriteArea(d, 0x08, a);
    FigureBlock extra{};
    extra[0x02] = 1;
    Put16(&extra[0x06], 0x0003);
    extra[0x0C] = 22;
    WriteBlock(d, 0x11, extra);
    const auto stats = ParseFigureStats(d);
    REQUIRE_OR_RETURN(stats.has_value());
    CHECK(stats->upgrades == 0x0805);
    CHECK(stats->hat == 0);
  }

  // A creation crystal (Air, Angel design): its second area pair holds the creation, the copy
  // after the main area in use, from the byte '0' on. Its class is read there, its XP is the first
  // part alone, and its upgrade bits are Flags1's fourteen.
  {
    FigureData d = CreateBlankFigure(682, 0x5202, {0x31, 0x32, 0x33, 0x34});
    Area older = MakeArea(500, 0, 0, 1);
    Area a = MakeArea(24800, 0, 0, 2);  // the newer copy, in the second area
    a[0x16] = 0x01;
    Put16(&a[0x10], 0xFFFF);  // all fourteen upgrade bits, then two of the element collection
    WriteArea(d, 0x08, older);
    WriteArea(d, 0x24, a);
    auto stats = ParseFigureStats(d);
    REQUIRE_OR_RETURN(stats.has_value());
    CHECK(!stats->creation_class.has_value());  // blank: no creation yet
    CHECK(stats->xp == 24800);
    CHECK(stats->upgrades == 0x3FFF);

    // Only the copy after the older main area holds anything: the one in use is raw zeros, which
    // decrypt to noise, so there is no creation to read, even when that noise starts with '0' (a
    // figure whose key makes it so, found by trying serials).
    {
      FigureData lone{};
      for (uint16_t serial = 0;; ++serial) {
        lone = CreateBlankFigure(682, 0x5202, {0x61, 0x62, uint8_t(serial >> 8), uint8_t(serial)});
        const auto noise = DecryptFigureBlock(lone, 0x2D);
        REQUIRE_OR_RETURN(noise.has_value());
        if ((*noise)[0x00] == '0') break;
        REQUIRE_OR_RETURN(serial != 0xFFFF);
      }
      WriteArea(lone, 0x08, older);
      WriteArea(lone, 0x24, a);
      FigureBlock head{};
      head[0x00] = '0';
      Put32(&head[0x08], 0x89ABCDEF);
      WriteBlock(lone, 0x11, head);
      stats = ParseFigureStats(lone);
      REQUIRE_OR_RETURN(stats.has_value());
      CHECK(!stats->creation_class.has_value());
    }

    // A creation in each copy; its third byte is no sequence, so only the main area decides.
    for (const uint8_t start : {uint8_t(0x11), uint8_t(0x2D)}) {
      FigureBlock head{};
      head[0x00] = '0';
      head[0x02] = start == 0x11 ? 5 : 4;
      Put16(&head[0x03], 0x1234);
      Put32(&head[0x08], 0x89ABCDEF);
      WriteBlock(d, start, head);
      FigureBlock with_class{};
      with_class[0x06] = start == 0x11 ? 2 : 11;  // Brawler in the older copy, Ninja in the newer
      WriteBlock(d, uint8_t(start + 5), with_class);
    }
    stats = ParseFigureStats(d);
    REQUIRE_OR_RETURN(stats.has_value());
    REQUIRE_OR_RETURN(stats->creation_class.has_value());
    CHECK(*stats->creation_class == 11);
    CHECK(stats->xp == 24800);
    CHECK(stats->level == 9);
  }

  // A crystal's name is UTF-8, in the two halves of the main area: accents stay, broken bytes go.
  {
    FigureData d = CreateBlankFigure(682, 0x5202, {0x41, 0x42, 0x43, 0x44});
    Area a = MakeArea(0, 0, 0, 1);
    const char name[] = "CHEVALIER T\xC3\x89" "N\xC3\x89" "BREUX";  // 22 bytes, past the first half
    std::memcpy(&a[0x20], name, 16);
    std::memcpy(&a[0x40], name + 16, sizeof(name) - 1 - 16);
    WriteArea(d, 0x08, a);
    auto stats = ParseFigureStats(d);
    REQUIRE_OR_RETURN(stats.has_value());
    CHECK(stats->nickname == name);

    a[0x40] = 0xC3;  // a lead byte without its continuation
    a[0x41] = 'X';
    a[0x42] = 0x00;
    WriteArea(d, 0x08, a);
    stats = ParseFigureStats(d);
    REQUIRE_OR_RETURN(stats.has_value());
    CHECK(stats->nickname == std::string(name, 16) + "X");

    const char c1[] = "A\xC2\x85" "B\xC2\xA0" "C";  // a C1 control (NEL) goes, a no-break space stays
    std::memset(&a[0x20], 0, 0x10);
    std::memset(&a[0x40], 0, 0x10);
    std::memcpy(&a[0x20], c1, sizeof(c1) - 1);
    WriteArea(d, 0x08, a);
    stats = ParseFigureStats(d);
    REQUIRE_OR_RETURN(stats.has_value());
    CHECK(stats->nickname == "AB\xC2\xA0" "C");
  }

  // Full gold (Extras): both copies get it, everything else stays, and the headers still check
  // out; a figure never played is left alone.
  {
    FigureData d = CreateBlankFigure(30, 0, {0x05, 0x06, 0x07, 0x08});
    CHECK(!SetFigureGold(d, kMaxFigureGold));
    Area a = MakeArea(5614, 455, 3151, 1);
    a[0x10] = 0x08;
    WriteArea(d, 0x08, a);
    Area b = MakeArea(5700, 300, 3200, 2);  // the newer copy
    b[0x10] = 0x0C;
    WriteArea(d, 0x24, b);
    const FigureData before = d;
    CHECK(SetFigureGold(d, kMaxFigureGold));
    auto stats = ParseFigureStats(d);
    REQUIRE_OR_RETURN(stats.has_value());
    CHECK(stats->gold == kMaxFigureGold);
    CHECK(stats->xp == 5700);
    CHECK(stats->play_seconds == 3200);
    CHECK(stats->upgrades == 0x0C);
    // The older copy too, should the game take that one.
    FigureData older = d;
    std::memset(older.data() + 0x24 * kBlockSize, 0, kBlockSize);
    stats = ParseFigureStats(older);
    REQUIRE_OR_RETURN(stats.has_value());
    CHECK(stats->gold == kMaxFigureGold);
    CHECK(stats->xp == 5614);
    // Only the two header blocks changed.
    for (size_t block = 0; block < kFigureSize / kBlockSize; ++block) {
      const bool same = std::memcmp(d.data() + block * kBlockSize, before.data() + block * kBlockSize,
                                    kBlockSize) == 0;
      CHECK(same == (block != 0x08 && block != 0x24));
    }
  }

  // Core of Light #193: a figure never played (both areas raw zeros) gets the save area the games write at a first
  // save, in the second area with sequence 1, holding only the gold; its three checksums as the games write them
  // (data blocks without the sector trailers: +0x0E the header with 05 00, +0x0C blocks 1-3, +0x0A blocks 4-6 and
  // 0xE0 zeros). Then it's an ordinary figure: a second call refuses, SetFigureGold works on it.
  {
    FigureData d = CreateBlankFigure(1, 0);
    CHECK(!ParseFigureStats(d).has_value());
    CHECK(CreateFigureSaveArea(d, kMaxFigureGold));
    auto stats = ParseFigureStats(d);
    REQUIRE_OR_RETURN(stats.has_value());
    CHECK(stats->gold == kMaxFigureGold);
    CHECK(stats->xp == 0);
    CHECK(stats->level == 1);
    for (uint8_t block = 0x08; block < 0x24; ++block) {  // the first area untouched
      bool zero = true;
      for (size_t k = 0; k < kBlockSize; ++k) zero = zero && d[size_t(block) * kBlockSize + k] == 0;
      CHECK(zero || (block + 1) % 4 == 0);
    }
    std::array<uint8_t, 7 * kBlockSize> area{};
    const uint8_t blocks[7] = {0x24, 0x25, 0x26, 0x28, 0x29, 0x2A, 0x2C};
    for (size_t i = 0; i < 7; ++i) {
      const auto plain = DecryptFigureBlock(d, blocks[i]);
      REQUIRE_OR_RETURN(plain.has_value());
      std::memcpy(area.data() + i * kBlockSize, plain->data(), kBlockSize);
    }
    CHECK(area[0x09] == 1);
    CHECK((area[0x03] | (area[0x04] << 8)) == kMaxFigureGold);
    FigureBlock header{};
    std::memcpy(header.data(), area.data(), kBlockSize);
    header[0x0E] = 0x05;
    header[0x0F] = 0x00;
    CHECK((area[0x0E] | (area[0x0F] << 8)) == FigureCrc16(header.data(), header.size()));
    CHECK((area[0x0C] | (area[0x0D] << 8)) == FigureCrc16(area.data() + kBlockSize, 3 * kBlockSize));
    std::array<uint8_t, 0x110> tail{};
    std::memcpy(tail.data(), area.data() + 4 * kBlockSize, 3 * kBlockSize);
    CHECK((area[0x0A] | (area[0x0B] << 8)) == FigureCrc16(tail.data(), tail.size()));
    CHECK(!CreateFigureSaveArea(d, 100));  // not blank any more
    CHECK(SetFigureGold(d, 100));
    stats = ParseFigureStats(d);
    REQUIRE_OR_RETURN(stats.has_value());
    CHECK(stats->gold == 100);
  }

  // Core of Light #215: a chase figure as it leaves its pack, level 5 (6000 XP) and 2100 gold, in the same first save
  // area; XP past Spyro's Adventure's part (33000) is cut there.
  {
    FigureData d = CreateBlankFigure(21, 0);
    CHECK(CreateFigureSaveArea(d, kChaseStartGold, kChaseStartXp));
    auto stats = ParseFigureStats(d);
    REQUIRE_OR_RETURN(stats.has_value());
    CHECK(stats->xp == 6000);
    CHECK(stats->level == 5);
    CHECK(stats->gold == 2100);
    FigureData big = CreateBlankFigure(21, 0);
    CHECK(CreateFigureSaveArea(big, 0, 99999));
    stats = ParseFigureStats(big);
    REQUIRE_OR_RETURN(stats.has_value());
    CHECK(stats->xp == 33000);
    CHECK(stats->level == 10);
  }

  return Finish("figure_stats");
}
