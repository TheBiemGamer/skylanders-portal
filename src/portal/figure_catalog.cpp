#include "portal/figure_catalog.h"

#include <algorithm>
#include <cctype>
#include <functional>
#include <iterator>
#include <system_error>
#include <tuple>
#include <unordered_map>

#include "portal/figure_file.h"
#include "portal/trap_villain.h"
#include "portal/skylander_catalog_data.h"
#include "portal_rex/utf8_path.h"

namespace skylanders::portal {

std::span<const SkylanderInfo> AllSkylanders() { return kSkylanderCatalog; }

const SkylanderInfo* FindSkylander(uint16_t id, uint16_t variant, bool* exact) {
  // The plainest version of the character: the lowest variant without its game nibble (no
  // LightCore, alternate deco or series bits: Jet-Vac 0x1000, not the Legendary 0x1403), then the
  // lowest variant; one that was never released only if there is nothing else. Checked against
  // RPCS3's lists (2021 and 2026-11): 200 of its 216 figures the catalog doesn't know exactly get
  // their own character; the rest get the plain version of a series figure, or another trap shape
  // of the same element (seven traps, whose variants differ from the real toys').
  auto rank = [](const SkylanderInfo& s) {
    return std::make_tuple(s.category == "Unreleased", s.variant & 0x0FFF, s.variant);
  };
  const SkylanderInfo* plainest = nullptr;
  for (const auto& sky : kSkylanderCatalog) {
    if (sky.id != id) continue;
    if (sky.variant == variant) {
      if (exact) *exact = true;
      return &sky;
    }
    if (!plainest || rank(sky) < rank(*plainest)) plainest = &sky;
  }
  if (exact) *exact = false;
  return plainest;
}

bool IsPlayableUnreleased(const SkylanderInfo& sky) {
  if (sky.category != "Unreleased") return false;
  // id, variant of each one a scripted run placed (a blank figure on the portal in a hub or level of
  // its game) and saw on screen, playable, with no crash in the log (2026-12-05, runs fig194).
  static constexpr std::pair<uint16_t, uint16_t> kChecked[] = {
      {999, 4096},    // Giants: Debug Minion (a placeholder creature, "DEBUG" on the panel)
      {3011, 9220},   // Swap Force: VVind-Up (Wind-Up)
      {476, 17679},   // Trap Team: Instant Food Fight (looks like Food Fight)
      {462, 17679},   // Trap Team: Instant Snap Shot (looks like Snap Shot)
      {3425, 17679},  // SuperChargers: Instant Dive-Clops
      {3412, 17679},  // SuperChargers: Instant Spitfire (in gold)
      {3415, 17679},  // SuperChargers: Instant Super Shot Stealth Elf (in gold)
      {3231, 17679},  // SuperChargers: Instant Dive Bomber (vehicles: taken, shown in the portal
      {3224, 17679},  // SuperChargers: Instant Hot Streak   intro; not driven in a race yet)
      {3228, 17679},  // SuperChargers: Instant Stealth Stinger
  };
  for (const auto& [id, variant] : kChecked) {
    if (sky.id == id && sky.variant == variant) return true;
  }
  return false;
}

const SkylanderInfo* ReleasedTwin(const SkylanderInfo& sky) {
  // FindSkylander's plainest version, among the released ones only.
  auto rank = [](const SkylanderInfo& s) { return std::make_tuple(s.variant & 0x0FFF, s.variant); };
  const SkylanderInfo* twin = nullptr;
  for (const auto& other : kSkylanderCatalog) {
    if (other.id != sky.id || other.category == "Unreleased") continue;
    if (!twin || rank(other) < rank(*twin)) twin = &other;
  }
  return twin;
}

namespace {

// From Rexxy1015's list in Core of Light #195 (2026-12-05: "every SSA chase is the exact same as the original
// figures from SSA, same IDs and all"), named in the catalog's style ("Glow-in-the-Dark"). Each base is the Spyro's
// Adventure core with that id (figure_catalog_test checks it).
constexpr SkylanderInfo kChaseTwins[] = {
    {4, 0, "Blue Bash", "Spyro's Adventure", "Chase Variants"},
    {16, 0, "Chrome Spyro", "Spyro's Adventure", "Chase Variants"},
    {32, 0, "Crystal Clear Cynder", "Spyro's Adventure", "Chase Variants"},
    {26, 0, "Crystal Clear Stealth Elf", "Spyro's Adventure", "Chase Variants"},
    {13, 0, "Crystal Clear Wham-Shell", "Spyro's Adventure", "Chase Variants"},
    {0, 0, "Crystal Clear Whirlwind", "Spyro's Adventure", "Chase Variants"},
    {27, 0, "Flocked Stump Smash", "Spyro's Adventure", "Chase Variants"},
    {2, 0, "Glow-in-the-Dark Warnado", "Spyro's Adventure", "Chase Variants"},
    {23, 0, "Glow-in-the-Dark Wrecking Ball", "Spyro's Adventure", "Chase Variants"},
    {12, 0, "Glow-in-the-Dark Zap", "Spyro's Adventure", "Chase Variants"},
    {30, 0, "Gold Chop Chop", "Spyro's Adventure", "Chase Variants"},
    {21, 0, "Gold Drill Sergeant", "Spyro's Adventure", "Chase Variants"},
    {11, 0, "Gold Flameslinger", "Spyro's Adventure", "Chase Variants"},
    {14, 0, "Green Gill Grunt", "Spyro's Adventure", "Chase Variants"},
    {32, 0, "Metallic Purple Cynder", "Spyro's Adventure", "Chase Variants"},
    {29, 0, "Pearl Hex", "Spyro's Adventure", "Chase Variants"},
    {24, 0, "Red Camo", "Spyro's Adventure", "Chase Variants"},
    {21, 0, "Red Drill Sergeant", "Spyro's Adventure", "Chase Variants"},
    {22, 0, "Silver Boomer", "Spyro's Adventure", "Chase Variants"},
    {6, 0, "Silver Dino-Rang", "Spyro's Adventure", "Chase Variants"},
    {9, 0, "Silver Eruptor", "Spyro's Adventure", "Chase Variants"},
};

// Figures known only by the name a player gives the file: one-off toys that hold another figure's data exactly
// (Core of Light #195, Rexxy1015: a "Happy Birthday Ben" Starcast is Clear Starcast's id and variant). A file named
// like one is that figure on the cards and the portal; no menu makes one (they aren't in ChaseTwins), as nothing on
// the toy tells it from its base. Its category is its base's (Clear Starcast is a chase variant itself).
constexpr SkylanderInfo kFileNameTwins[] = {
    {617, 20513, "Happy Birthday Ben Starcast", "Imaginators", "Chase Variants"},
};

// Other names a player may give such a file: the same toy, so the same entry (one version on its card, not two).
struct FileNameAlias {
  std::string_view name;
  size_t twin;  // index into kFileNameTwins
};
constexpr FileNameAlias kFileNameAliases[] = {
    {"Birthday Ben Starcast", 0},
};

// A player's own file name: letters and digits only, case folded ("Happy-Birthday-Ben Starcast", "happy birthday
// ben's starcast" -> "happybirthdaybensstarcast"; the apostrophe goes, its s stays).
bool SameWords(std::string_view a, std::string_view b) {
  auto next = [](std::string_view s, size_t& i) {
    while (i < s.size() && !std::isalnum(static_cast<unsigned char>(s[i]))) ++i;
    return i < s.size() ? std::tolower(static_cast<unsigned char>(s[i++])) : -1;
  };
  size_t i = 0, j = 0;
  for (;;) {
    const int x = next(a, i), y = next(b, j);
    if (x != y) return false;
    if (x < 0) return true;
  }
}

bool SameLetters(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
  }
  return true;
}

}  // namespace

std::span<const SkylanderInfo> ChaseTwins() { return kChaseTwins; }

std::span<const SkylanderInfo> FileNameTwins() { return kFileNameTwins; }

bool IsChaseTwin(const SkylanderInfo* sky) {
  // std::less: a total order also for pointers into other arrays (the catalog, split copies), where < is unspecified.
  const std::less<const SkylanderInfo*> before;
  auto in = [&](std::span<const SkylanderInfo> twins) {
    return !before(sky, twins.data()) && before(sky, twins.data() + twins.size());
  };
  return sky && (in(kChaseTwins) || in(kFileNameTwins));
}

bool IsMadeChaseTwin(const SkylanderInfo* sky) {
  const std::less<const SkylanderInfo*> before;
  return sky && !before(sky, std::begin(kChaseTwins)) && before(sky, std::end(kChaseTwins));
}

const SkylanderInfo* ChaseTwinBase(const SkylanderInfo& twin) {
  bool exact = false;
  const SkylanderInfo* base = FindSkylander(twin.id, twin.variant, &exact);
  return exact ? base : nullptr;
}

const SkylanderInfo* ChaseTwinOfFile(const std::filesystem::path& path, uint16_t id, uint16_t variant) {
  const std::u8string u8 = path.stem().u8string();
  std::string_view stem(reinterpret_cast<const char*>(u8.data()), u8.size());
  // UniqueFigurePath's " (2)", " (3)", ... for a second file of one name.
  if (stem.size() > 4 && stem.back() == ')') {
    const size_t open = stem.rfind(" (");
    if (open != std::string_view::npos && open + 3 < stem.size() &&
        std::all_of(stem.begin() + open + 2, stem.end() - 1, [](char c) { return c >= '0' && c <= '9'; })) {
      stem = stem.substr(0, open);
    }
  }
  // A real toy's copy is "<name> <uid>", eight hex digits (real_portal_bridge.cpp): a Spyro's Adventure chase toy's
  // copy renamed to its chase name ("Red Drill Sergeant 44332211") is that chase figure (Core of Light #219). Only
  // for these: no menu or real toy makes a file-name twin's copy.
  std::string_view chase_stem = stem;
  if (stem.size() > 9 && stem[stem.size() - 9] == ' ' &&
      std::all_of(stem.end() - 8, stem.end(), [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; })) {
    chase_stem = stem.substr(0, stem.size() - 9);
  }
  for (const SkylanderInfo& twin : kChaseTwins) {
    if (twin.id == id && twin.variant == variant && (SameLetters(stem, twin.name) || SameLetters(chase_stem, twin.name))) {
      return &twin;
    }
  }
  for (const SkylanderInfo& twin : kFileNameTwins) {
    if (twin.id == id && twin.variant == variant && SameWords(stem, twin.name)) return &twin;
  }
  for (const FileNameAlias& alias : kFileNameAliases) {
    const SkylanderInfo& twin = kFileNameTwins[alias.twin];
    if (twin.id == id && twin.variant == variant && SameWords(stem, alias.name)) return &twin;
  }
  return nullptr;
}

namespace {

std::string Lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return s;
}

std::string TopLevelFolder(const std::filesystem::path& root, const std::filesystem::path& file) {
  std::error_code ec;
  auto rel = std::filesystem::relative(file, root, ec);
  if (ec || rel.empty()) return {};
  auto first = rel.begin();
  if (first == rel.end()) return {};
  // If the first component is the filename itself, the file sits directly under root.
  auto next = first;
  ++next;
  if (next == rel.end()) return {};
  return first->string();
}

// Strips a leading "N. " release-numbering prefix and normalizes "_s " to "'s ", so a folder
// named either "1. Spyro's Adventure" (a user's own numbered dump folder) or plain "Spyro's
// Adventure" (as CreateAndPlaceFigure names it) both match the same catalog game name.
std::string NormalizeGameName(std::string_view raw) {
  std::string s(raw);
  size_t i = 0;
  while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
  if (i > 0 && i < s.size() && s[i] == '.') {
    s.erase(0, i + 1);
    while (!s.empty() && s.front() == ' ') s.erase(0, 1);
  }
  size_t pos = s.find("_s ");
  if (pos != std::string::npos) s.replace(pos, 3, "'s ");
  return s;
}

// Release order for the six mainline games, so the picker and creation lists both group games
// chronologically instead of alphabetically. Unrecognized game names (a custom folder, or "no
// game" for a loose file) sort after all known games, so nothing is hidden or misplaced.
int GameReleaseRank(const std::string& game) {
  if (game.empty()) return 0;
  static const std::unordered_map<std::string, int> kOrder = {
      {"Spyro's Adventure", 1}, {"Giants", 2},   {"Swap Force", 3},
      {"Trap Team", 4},         {"SuperChargers", 5}, {"Imaginators", 6},
  };
  auto it = kOrder.find(NormalizeGameName(game));
  return it != kOrder.end() ? it->second : 999;
}

std::string ResolveDisplayName(const std::filesystem::path& path, const std::string& fallback) {
  auto data = LoadFigureFile(path);
  if (!data) return fallback;
  std::string name = FigureDisplayName(*data);
  return name.empty() ? fallback : name;
}

}  // namespace

std::string FigureDisplayName(const FigureData& data) {
  if (auto trap = ReadTrapVillain(data); trap && trap->villain_id != 0) {
    if (const TrapVillain* v = FindTrapVillain(trap->villain_id, trap->variant)) {
      return std::string(v->name);
    }
  }
  bool exact = false;
  if (const SkylanderInfo* sky = FindSkylander(ReadFigureId(data), ReadFigureVariant(data), &exact); sky && exact) {
    return std::string(sky->name);
  }
  return {};
}

std::vector<FigureCatalogEntry> ScanFigureCatalog(const std::filesystem::path& root) {
  std::vector<FigureCatalogEntry> entries;
  std::error_code ec;
  if (!std::filesystem::is_directory(root, ec) || ec) return entries;

  std::filesystem::recursive_directory_iterator it(
      root, std::filesystem::directory_options::skip_permission_denied, ec);
  std::filesystem::recursive_directory_iterator end;
  for (; !ec && it != end; it.increment(ec)) {
    if (!it->is_regular_file(ec) || ec) continue;
    const auto& path = it->path();
    // UTF-8, not path::string(): that throws for a name outside the Windows code page (a star or
    // Japanese letters; Core of Light #60, TheBiemGamer) and took the whole list down.
    // .sky and .bin too (IsFigureFileName): RPCS3's, Dolphin's and Cemu's virtual figures and raw
    // NFC dumps hold the same 1 KB of toy data as a .dump, so they play as they are (Core of Light
    // #88). A .bin or .dmp (another dump tool's name; Discussions #79) of another size is something
    // else (a crash dump) and stays out.
    if (!IsFigureFileName(path)) continue;
    std::error_code size_ec;
    const std::string ext = Lower(Utf8Path(path.extension()));
    if ((ext == ".bin" || ext == ".dmp") && it->file_size(size_ec) != kFigureSize) continue;
    const std::string name = Utf8Path(path.stem());
    entries.push_back({name, ResolveDisplayName(path, name), TopLevelFolder(root, path), path});
  }

  std::sort(entries.begin(), entries.end(), [](const FigureCatalogEntry& a, const FigureCatalogEntry& b) {
    const int ra = GameReleaseRank(a.game), rb = GameReleaseRank(b.game);
    if (ra != rb) return ra < rb;
    const auto ag = Lower(a.game), bg = Lower(b.game);
    if (ag != bg) return ag < bg;
    return Lower(a.name) < Lower(b.name);
  });
  return entries;
}

}  // namespace skylanders::portal
