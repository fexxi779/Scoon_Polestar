// GuideFollower - Polestar leveling guides for the self-bot (Scoon's Polestar patch). See GuideFollower.h.

#include "PhasingHandler.h"
#include "Bot/Guide/GuideFollower.h"
#include "Bot/Guide/GuideView.h"
#include "Bot/Guide/CraftMode.h"

#include "DatabaseEnv.h"
#include "DB2Stores.h"
#include "Formulas.h"
#include "GameTime.h"
#include "Log.h"
#include "Map.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "ItemTemplate.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "QuestDef.h"
#include "ReputationMgr.h"
#include "SharedDefines.h"
#include "SpawnData.h"
#include "StringFormat.h"
#include "Timer.h"
#include "Chat.h"
#include "Group.h"
#include "Creature.h"
#include "GridNotifiersImpl.h"
#include "GridNotifiers.h"
#include "CellImpl.h"
#include "Cell.h"
#include "Trainer.h"
#include "Item.h"
#include "PathGenerator.h"        // Scoon 2026-12-13: PlanWalkDetour
#include "PlayerbotMovement.h"    // BotMovement::SehSafeCalculatePath
#include "Services.h"
#include "Fleet/OwnerRegistry.h"
#include "Api/BotTradeShop.h"
#include "Api/BotLanguage.h"
#include "Bot/BotSnapshot.h"
#include "Bot/QuestObjectiveLocations.h"   // QuestItemDropsFrom* (quest targets)
#include "QuestDef.h"
#include "WorldSession.h"
#include "CharacterCache.h"
#include "ObjectAccessor.h"
#include "Config.h"
#include "Fleet/BotIdentityRegistry.h"
#include "Session/BotSessionMgr.h"
#include "Errors.h"   // rapidjson's RAPIDJSON_ASSERT is WPAssert in this tree
#include <rapidjson/document.h>

#include <algorithm>
#include <array>
#include <list>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Playerbot::Guide {

namespace {

enum class GT : uint8 { Accept, Turnin, Work, Goto, Train, GetFp, Fly, SetHome, Abandon, Level, Skip, Buy };

enum class CK : uint8 { OnQuest, Complete, TurnedIn, Has, Level, Money, Skill, Knows, Taxi, Zone, Subzone, Rep, Done,
                        Available, Never, Always };

struct Cond
{
    CK kind = CK::Always;
    bool neg = false;
    std::vector<uint32> q;
    uint32 n = 0, item = 0, node = 0, area = 0, skill = 0, spell = 0, faction = 0, standing = 0;
    float frac = 0.f;
    std::string label;
};

struct Filter
{
    uint32 class_mask = 0;            // 0 = any
    std::vector<std::string> races;   // empty = any (ChrRaces ClientFileString)
    uint8 faction = 0;                // 0 any, 1 Alliance, 2 Horde
};

struct Pos { bool ok = false; uint32 map = 0; float x = 0.f, y = 0.f, z = 0.f; bool has_z = false; };

struct Cand { uint32 npc = 0; uint32 class_mask = 0; uint8 faction = 0; Pos pos; };

struct Goal
{
    GT type = GT::Skip;
    std::string t;
    uint32 quest = 0, npc = 0, object = 0, item = 0, count = 0, oi = 0, node = 0, area = 0, level = 0;
    uint32 qlvl = 0;            // quest level (Polestar), for skipping quests gone gray
    bool optional = false;
    Filter only;
    Pos pos;
    std::vector<std::array<float, 3>> spots;   // world, on pos.map
    std::vector<Cand> cand;
};

struct Step
{
    std::string title, label;
    std::vector<Goal> goals;
    std::vector<Cond> when;
    Filter only;
    std::vector<std::pair<Cond, std::string>> skipto;
};

struct GuideDef
{
    std::string id, title;
    uint8 faction = 0;
    std::vector<std::string> races;
    uint32 min_level = 0, max_level = 0;
    std::vector<std::string> next;
    std::vector<Step> steps;
    std::unordered_map<std::string, uint16> labels;
};

struct Progress
{
    bool enabled = false;
    std::string guide;
    uint16 step = 0;
    uint32 gen = 1;
    uint64 done_mask = 0;      // goals of the current step already done
    int cur_goal = -1;
    uint32 goal_since = 0;     // game seconds the current goal became current
    uint32 last_seen = 0;      // game seconds of the last BuildView (a gap pauses the goal timer)
    bool dirty = false;        // step / guide changed since the last save
};

struct EraFrame { uint32 map; float left, right, top, bottom; };

std::mutex g_mx;
bool g_loaded = false, g_ok = false;
std::unordered_map<std::string, GuideDef> g_guides;
std::unordered_map<uint64, Progress> g_prog;
// Scoon 2026-12-13: quests whose goal was given up (timed out, no mob seen, nobody there), per character: quest -> until (game s).
// The rewind below leaves them alone until then, so a give-up and a rewind don't take turns.
std::unordered_map<uint64, std::unordered_map<uint32, uint32>> g_gaveup;
std::unordered_map<uint64, uint32> g_rewind_at;   // last rewind check (game s)
std::unordered_map<uint64, std::unordered_map<uint32, uint32>> g_no_rewind;   // bot -> quest -> no rewind to it until (game s), under g_mx
void NoteGaveUp(uint64 guid, uint32 quest, uint32 now) { if (quest) g_gaveup[guid][quest] = now + 1200; }
bool GaveUp(uint64 guid, uint32 quest, uint32 now)
{
    auto it = g_gaveup.find(guid);
    if (it == g_gaveup.end()) return false;
    auto q = it->second.find(quest);
    return q != it->second.end() && now < q->second;
}

uint32 ClassMask(rapidjson::Value const& arr)
{
    static const std::pair<char const*, uint32> kC[] = { {"WARRIOR", CLASS_WARRIOR}, {"PALADIN", CLASS_PALADIN}, {"HUNTER", CLASS_HUNTER},
        {"ROGUE", CLASS_ROGUE}, {"PRIEST", CLASS_PRIEST}, {"DEATHKNIGHT", CLASS_DEATH_KNIGHT}, {"SHAMAN", CLASS_SHAMAN}, {"MAGE", CLASS_MAGE},
        {"WARLOCK", CLASS_WARLOCK}, {"MONK", CLASS_MONK}, {"DRUID", CLASS_DRUID}, {"DEMONHUNTER", CLASS_DEMON_HUNTER} };
    uint32 m = 0;
    if (!arr.IsArray()) return 0;
    for (auto const& v : arr.GetArray())
        if (v.IsString())
            for (auto const& [n, c] : kC)
                if (std::string_view(v.GetString()) == n) m |= 1u << c;
    return m;
}

uint8 FactionOf(std::string_view s)
{
    if (s == "Alliance" || s == "A") return 1;
    if (s == "Horde" || s == "H") return 2;
    return 0;
}

uint32 U(rapidjson::Value const& o, char const* k)
{
    auto it = o.FindMember(k);
    if (it == o.MemberEnd()) return 0;
    if (it->value.IsUint()) return it->value.GetUint();
    if (it->value.IsInt()) return uint32(std::max(0, it->value.GetInt()));
    if (it->value.IsNumber()) return uint32(std::max(0.0, it->value.GetDouble()));
    return 0;
}

bool F(rapidjson::Value const& o, char const* k, float& out)
{
    auto it = o.FindMember(k);
    if (it == o.MemberEnd() || !it->value.IsNumber()) return false;
    out = float(it->value.GetDouble());
    return true;
}

void ReadFilter(rapidjson::Value const& o, Filter& f)
{
    auto it = o.FindMember("only");
    if (it == o.MemberEnd() || !it->value.IsObject()) return;
    auto const& on = it->value;
    if (on.HasMember("classes")) f.class_mask = ClassMask(on["classes"]);
    if (on.HasMember("races") && on["races"].IsArray())
        for (auto const& r : on["races"].GetArray()) if (r.IsString()) f.races.emplace_back(r.GetString());
    if (on.HasMember("factions") && on["factions"].IsArray() && on["factions"].Size() == 1 && on["factions"][0].IsString())
        f.faction = FactionOf(on["factions"][0].GetString());
}

void ReadConds(rapidjson::Value const& v, std::vector<Cond>& out)
{
    auto one = [&](rapidjson::Value const& c)
    {
        if (!c.IsObject() || !c.HasMember("k") || !c["k"].IsString()) return;
        Cond d;
        std::string_view k = c["k"].GetString();
        d.neg = c.HasMember("neg") && c["neg"].IsBool() && c["neg"].GetBool();
        if (c.HasMember("q"))
        {
            if (c["q"].IsArray()) { for (auto const& x : c["q"].GetArray()) if (x.IsUint()) d.q.push_back(x.GetUint()); }
            else if (c["q"].IsUint()) d.q.push_back(c["q"].GetUint());
        }
        d.n = U(c, "n"); d.item = U(c, "item"); d.node = U(c, "node"); d.area = U(c, "area"); d.skill = U(c, "skillLine");
        d.spell = U(c, "spell"); d.faction = U(c, "faction"); d.standing = U(c, "standing");
        F(c, "frac", d.frac);
        if (c.HasMember("label") && c["label"].IsString()) d.label = c["label"].GetString();
        if (k == "onquest") d.kind = CK::OnQuest;
        else if (k == "complete") d.kind = CK::Complete;
        else if (k == "turnedin") d.kind = CK::TurnedIn;
        else if (k == "has") d.kind = CK::Has;
        else if (k == "level") d.kind = CK::Level;
        else if (k == "money") d.kind = CK::Money;
        else if (k == "skill") d.kind = CK::Skill;
        else if (k == "knows") d.kind = CK::Knows;
        else if (k == "taxi") d.kind = CK::Taxi;
        else if (k == "zone") d.kind = CK::Zone;
        else if (k == "subzone") d.kind = CK::Subzone;
        else if (k == "rep") d.kind = CK::Rep;
        else if (k == "done") d.kind = CK::Done;
        else if (k == "available") d.kind = CK::Available;
        else if (k == "group" || k == "dungeon") d.kind = CK::Never;   // group quests and dungeons are left out solo
        else d.kind = CK::Always;
        out.push_back(std::move(d));
    };
    if (v.IsArray()) { for (auto const& c : v.GetArray()) one(c); }
    else one(v);
}

GT TypeOf(std::string_view t)
{
    if (t == "accept") return GT::Accept;
    if (t == "turnin") return GT::Turnin;
    if (t == "kill" || t == "collect" || t == "use" || t == "interact" || t == "complete" || t == "talk") return GT::Work;
    if (t == "goto" || t == "enter") return GT::Goto;
    if (t == "train") return GT::Train;
    if (t == "getfp") return GT::GetFp;
    if (t == "fly") return GT::Fly;
    if (t == "sethome") return GT::SetHome;
    if (t == "abandon") return GT::Abandon;
    if (t == "level") return GT::Level;
    if (t == "buy") return GT::Buy;    // Scoon 2026-12-01: quest materials from a vendor (Rhapsody Malt for Beer Basted Boar Ribs)
    return GT::Skip;   // note, vendor, auction, die, emote ...
}

// ---- map coordinates ----
std::unordered_map<uint32, EraFrame> g_era;
std::unordered_map<uint32, std::vector<UiMapAssignmentEntry const*>> g_assign;

bool UiToWorld(uint32 ui_map, float xpct, float ypct, bool era, Pos& out)
{
    float const u = xpct / 100.f, v = ypct / 100.f;
    if (era)
    {
        auto it = g_era.find(ui_map);
        if (it == g_era.end()) return false;
        EraFrame const& e = it->second;
        out.map = e.map;
        out.x = e.top + (e.bottom - e.top) * v;
        out.y = e.left + (e.right - e.left) * u;
        out.ok = true;
        return true;
    }
    auto it = g_assign.find(ui_map);
    if (it == g_assign.end()) return false;
    UiMapAssignmentEntry const* best = nullptr;
    float best_area = 0.f;
    for (UiMapAssignmentEntry const* a : it->second)
    {
        if (a->MapID < 0) continue;
        if (u < a->UiMin.X - 1e-4f || u > a->UiMax.X + 1e-4f || v < a->UiMin.Y - 1e-4f || v > a->UiMax.Y + 1e-4f) continue;
        float const area = (a->UiMax.X - a->UiMin.X) * (a->UiMax.Y - a->UiMin.Y);
        if (!best || area < best_area || (area == best_area && a->OrderIndex < best->OrderIndex)) { best = a; best_area = area; }
    }
    if (!best) return false;
    float const ux = best->UiMax.X - best->UiMin.X, uy = best->UiMax.Y - best->UiMin.Y;
    if (ux <= 0.f || uy <= 0.f) return false;
    // Inverse of DB2Manager::GetUiMapPosition (x and y are swapped between world and UI).
    float const rel_y = (best->UiMax.X - u) / ux;
    float const rel_x = (best->UiMax.Y - v) / uy;
    out.map = uint32(best->MapID);
    out.x = best->Region[0].X + rel_x * (best->Region[1].X - best->Region[0].X);
    out.y = best->Region[0].Y + rel_y * (best->Region[1].Y - best->Region[0].Y);
    out.ok = true;
    return true;
}

// Spawns of the guide's npcs / objects, to put a goal on the real spawn (map coords are rounded to 0.01%).
std::unordered_map<uint32, std::vector<std::array<float, 4>>> g_npc_spawns, g_go_spawns;

void SnapToSpawn(std::unordered_map<uint32, std::vector<std::array<float, 4>>> const& idx, uint32 entry, Pos& p, uint32& far_count)
{
    auto it = idx.find(entry);
    if (it == idx.end() || it->second.empty()) return;
    std::array<float, 4> const* best = nullptr;
    float best_d = 0.f;
    for (auto const& s : it->second)
    {
        if (p.ok && uint32(s[0]) != p.map) continue;
        float const d = p.ok ? (s[1] - p.x) * (s[1] - p.x) + (s[2] - p.y) * (s[2] - p.y) : 0.f;
        if (!best || d < best_d) { best = &s; best_d = d; }
    }
    if (!best)
    {
        if (p.ok || it->second.size() != 1) return;
        best = &it->second.front();
    }
    if (p.ok && best_d > 150.f * 150.f) { ++far_count; return; }   // map point and spawn disagree: keep the map point
    p.ok = true; p.map = uint32((*best)[0]); p.x = (*best)[1]; p.y = (*best)[2]; p.z = (*best)[3]; p.has_z = true;
}

// Scoon 2026-11-29: a kill / use goal's hotspots moved onto the nearest real spawn of its npc or object (within 60 y). Polestar's map points
// can sit just off the walkable ground (a slope, a cliff edge): the walk to them found no path (dstpoly 0) and the bot climbed the ridge above
// the Coldridge troll whelps in 50 y straight steps, refused at each cliff ([terrain_walk] refuse:cliff, [path_fail] NoPath). A spawn is
// where the mob stands, on the mesh. A spot with no spawn that close keeps its map point. Returns how many spots moved.
uint32 SnapSpotsToSpawns(std::unordered_map<uint32, std::vector<std::array<float, 4>>> const& idx, uint32 entry, uint32 map,
                         std::vector<std::array<float, 3>>& spots)
{
    auto it = idx.find(entry);
    if (it == idx.end() || it->second.empty()) return 0;
    uint32 moved = 0;
    for (auto& sp : spots)
    {
        std::array<float, 4> const* best = nullptr;
        float best_d = 60.f * 60.f;
        for (auto const& s : it->second)
        {
            if (uint32(s[0]) != map) continue;
            float const d = (s[1] - sp[0]) * (s[1] - sp[0]) + (s[2] - sp[1]) * (s[2] - sp[1]);
            if (d < best_d) { best = &s; best_d = d; }
        }
        if (!best) continue;
        sp = { (*best)[1], (*best)[2], (*best)[3] };
        ++moved;
    }
    return moved;
}

void ReadPos(rapidjson::Value const& o, uint32& cur_map, bool& cur_era, Pos& out)
{
    uint32 m = U(o, "map");
    bool era = o.HasMember("f") && o["f"].IsString() && std::string_view(o["f"].GetString()) == "e";
    if (m) { cur_map = m; cur_era = era; } else { m = cur_map; era = o.HasMember("f") ? era : cur_era; }
    float x = 0.f, y = 0.f;
    if (!m || !F(o, "x", x) || !F(o, "y", y)) return;
    if (!UiToWorld(m, x, y, era, out)) return;
    float z = 0.f;
    if (F(o, "z", z)) { out.z = z; out.has_z = true; }
}

void ParseSpots(char const* packed, uint32 ui_map, bool era, Goal& g)
{
    std::string s(packed);
    size_t start = 0;
    while (start < s.size() && g.spots.size() < 16)
    {
        size_t end = s.find(';', start);
        if (end == std::string::npos) end = s.size();
        std::string part = s.substr(start, end - start);
        start = end + 1;
        float v[3] = { 0.f, 0.f, 0.f };
        bool has[3] = { false, false, false };
        size_t p = 0;
        for (int i = 0; i < 3; ++i)
        {
            size_t c = part.find(',', p);
            std::string tok = part.substr(p, c == std::string::npos ? std::string::npos : c - p);
            if (!tok.empty()) { v[i] = std::strtof(tok.c_str(), nullptr); has[i] = true; }
            if (c == std::string::npos) break;
            p = c + 1;
        }
        if (!has[0] || !has[1]) continue;
        Pos w;
        if (!UiToWorld(ui_map, v[0], v[1], era, w)) continue;
        if (g.pos.ok && w.map != g.pos.map) continue;
        if (!g.pos.ok) { g.pos = w; g.pos.z = has[2] ? v[2] : 0.f; g.pos.has_z = has[2]; }
        g.spots.push_back({ w.x, w.y, has[2] ? v[2] : (g.pos.has_z ? g.pos.z : 0.f) });
    }
}

void SplitList(std::string const& s, std::vector<std::string>& out)
{
    size_t a = 0;
    while (a <= s.size())
    {
        size_t b = s.find(',', a);
        if (b == std::string::npos) b = s.size();
        if (b > a) out.push_back(s.substr(a, b - a));
        a = b + 1;
    }
}

void LoadLocked()
{
    g_loaded = true; g_ok = false;
    g_guides.clear(); g_era.clear(); g_assign.clear(); g_npc_spawns.clear(); g_go_spawns.clear();
    uint32 const t0 = getMSTime();

    for (UiMapAssignmentEntry const* a : sUiMapAssignmentStore)
        g_assign[a->UiMapID].push_back(a);

    if (QueryResult r = WorldDatabase.Query("SELECT ui_map, map, w_left, w_right, w_top, w_bottom FROM scoon_guide_frame"))
        do
        {
            Field* f = r->Fetch();
            g_era[f[0].GetUInt32()] = EraFrame{ f[1].GetUInt32(), f[2].GetFloat(), f[3].GetFloat(), f[4].GetFloat(), f[5].GetFloat() };
        } while (r->NextRow());

    QueryResult gr = WorldDatabase.Query("SELECT guide, title, faction, races, min_level, max_level, next_guides FROM scoon_guide");
    if (!gr)
    {
        TC_LOG_ERROR("playerbot.v2", "[guide] no scoon_guide rows: import scoon_polestar_guides.sql into the world database");
        return;
    }
    do
    {
        Field* f = gr->Fetch();
        GuideDef d;
        d.id = f[0].GetString(); d.title = f[1].GetString(); d.faction = f[2].GetUInt8();
        SplitList(f[3].GetString(), d.races);
        d.min_level = f[4].GetUInt8(); d.max_level = f[5].GetUInt8();
        SplitList(f[6].GetString(), d.next);
        g_guides.emplace(d.id, std::move(d));
    } while (gr->NextRow());

    uint32 steps = 0, goals = 0, nopos = 0, far = 0, resolved = 0;
    // Scoon 2026-11-30: an accept / turn-in goal may name only its quest (the endgame guides, scoon_endgame_guides.sql): its npc or
    // object comes from the quest starter / ender tables, and its spot from that npc's spawn below.
    std::unordered_multimap<uint32, uint32> npc_starters, go_starters;   // quest -> creature / gameobject entry
    for (auto const& [entry, quest] : *sObjectMgr->GetCreatureQuestRelationMapHACK()) npc_starters.emplace(quest, entry);
    for (auto const& [entry, quest] : *sObjectMgr->GetGOQuestRelationMapHACK()) go_starters.emplace(quest, entry);
    std::unordered_map<std::string, std::pair<uint32, bool>> frame_carry;   // last map/era per guide
    if (QueryResult sr = WorldDatabase.Query("SELECT guide, step, title, data FROM scoon_guide_step ORDER BY guide, step"))
        do
        {
            Field* f = sr->Fetch();
            auto git = g_guides.find(f[0].GetString());
            if (git == g_guides.end()) continue;
            GuideDef& gd = git->second;
            rapidjson::Document doc;
            std::string const data = f[3].GetString();
            if (doc.Parse(data.c_str()).HasParseError() || !doc.IsObject()) continue;
            Step st;
            st.title = f[2].GetString();
            if (doc.HasMember("label") && doc["label"].IsString()) st.label = doc["label"].GetString();
            if (doc.HasMember("when")) ReadConds(doc["when"], st.when);
            ReadFilter(doc, st.only);
            if (doc.HasMember("skipto") && doc["skipto"].IsArray())
                for (auto const& sk : doc["skipto"].GetArray())
                    if (sk.IsObject() && sk.HasMember("to") && sk["to"].IsString() && sk.HasMember("when"))
                    {
                        std::vector<Cond> c;
                        ReadConds(sk["when"], c);
                        if (!c.empty()) st.skipto.emplace_back(c.front(), sk["to"].GetString());
                    }
            auto& carry = frame_carry[gd.id];
            if (doc.HasMember("goals") && doc["goals"].IsArray())
                for (auto const& go : doc["goals"].GetArray())
                {
                    if (!go.IsObject() || !go.HasMember("t") || !go["t"].IsString()) continue;
                    Goal g;
                    g.t = go["t"].GetString();
                    g.type = TypeOf(g.t);
                    g.quest = U(go, "quest"); g.npc = U(go, "npc"); g.object = U(go, "object"); g.item = U(go, "item");
                    g.count = U(go, "count"); g.oi = U(go, "oi"); g.node = U(go, "node"); g.area = U(go, "area"); g.level = U(go, "level"); g.qlvl = U(go, "qlvl");
                    g.optional = go.HasMember("optional") && go["optional"].IsBool() && go["optional"].GetBool();
                    if (g.quest && !g.npc && !g.object && (g.type == GT::Accept || g.type == GT::Turnin))
                    {
                        if (g.type == GT::Accept)
                        {
                            if (auto it = npc_starters.find(g.quest); it != npc_starters.end()) g.npc = it->second;
                            else if (auto ig = go_starters.find(g.quest); ig != go_starters.end()) g.object = ig->second;
                        }
                        else
                        {
                            auto nb = sObjectMgr->GetCreatureQuestInvolvedRelationReverseBounds(g.quest);
                            if (nb.begin() != nb.end()) g.npc = nb.begin()->second;
                            else
                            {
                                auto gb = sObjectMgr->GetGOQuestInvolvedRelationReverseBounds(g.quest);
                                if (gb.begin() != gb.end()) g.object = gb.begin()->second;
                            }
                        }
                        if (g.npc || g.object) ++resolved;
                    }
                    ReadFilter(go, g.only);
                    ReadPos(go, carry.first, carry.second, g.pos);
                    if (go.HasMember("spotsPacked") && go["spotsPacked"].IsString() && carry.first)
                        ParseSpots(go["spotsPacked"].GetString(), U(go, "map") ? U(go, "map") : carry.first,
                                   go.HasMember("f") ? (go["f"].IsString() && std::string_view(go["f"].GetString()) == "e") : carry.second, g);
                    if (go.HasMember("cand") && go["cand"].IsArray())
                        for (auto const& c : go["cand"].GetArray())
                        {
                            if (!c.IsObject()) continue;
                            Cand cd;
                            cd.npc = U(c, "npc");
                            if (c.HasMember("classes")) cd.class_mask = ClassMask(c["classes"]);
                            if (c.HasMember("faction") && c["faction"].IsString())
                                cd.faction = std::string_view(c["faction"].GetString()) == "AH" ? 0 : FactionOf(c["faction"].GetString());
                            uint32 cm = 0; bool ce = false;
                            ReadPos(c, cm, ce, cd.pos);
                            g.cand.push_back(std::move(cd));
                        }
                    if (g.npc) g_npc_spawns[g.npc];
                    if (g.object) g_go_spawns[g.object];
                    for (auto const& c : g.cand) if (c.npc) g_npc_spawns[c.npc];
                    st.goals.push_back(std::move(g));
                    ++goals;
                }
            uint16 const idx = uint16(gd.steps.size());
            if (!st.label.empty()) gd.labels.emplace(st.label, idx);
            gd.steps.push_back(std::move(st));
            ++steps;
        } while (sr->NextRow());

    // Real spawns for every npc / object the guides name (one pass over the spawn tables).
    for (auto const& [id, data] : sObjectMgr->GetAllCreatureData())
    {
        auto it = g_npc_spawns.find(data.id);
        if (it != g_npc_spawns.end() && it->second.size() < 64)
            it->second.push_back({ float(data.mapId), data.spawnPoint.GetPositionX(), data.spawnPoint.GetPositionY(), data.spawnPoint.GetPositionZ() });
    }
    for (auto const& [id, data] : sObjectMgr->GetAllGameObjectData())
    {
        auto it = g_go_spawns.find(data.id);
        if (it != g_go_spawns.end() && it->second.size() < 64)
            it->second.push_back({ float(data.mapId), data.spawnPoint.GetPositionX(), data.spawnPoint.GetPositionY(), data.spawnPoint.GetPositionZ() });
    }
    uint32 spots_snapped = 0;
    for (auto& [id, gd] : g_guides)
        for (Step& st : gd.steps)
            for (Goal& g : st.goals)
            {
                if (g.type == GT::Accept || g.type == GT::Turnin || g.type == GT::Train || g.type == GT::GetFp || g.type == GT::SetHome
                    || (g.type == GT::Work && (g.t == "talk" || g.t == "interact")))
                {
                    if (g.npc) SnapToSpawn(g_npc_spawns, g.npc, g.pos, far);
                    else if (g.object) SnapToSpawn(g_go_spawns, g.object, g.pos, far);
                }
                for (Cand& c : g.cand) if (c.npc) SnapToSpawn(g_npc_spawns, c.npc, c.pos, far);
                if (g.type == GT::Work && g.t != "talk" && g.t != "interact" && g.pos.ok && !g.spots.empty())
                {
                    if (g.npc) spots_snapped += SnapSpotsToSpawns(g_npc_spawns, g.npc, g.pos.map, g.spots);
                    else if (g.object) spots_snapped += SnapSpotsToSpawns(g_go_spawns, g.object, g.pos.map, g.spots);
                }
                else if (g.type == GT::Work && g.t != "talk" && g.t != "interact" && g.pos.ok && g.spots.empty())
                {
                    // No hotspots: the one map point goes onto the nearest spawn (SnapToSpawn keeps it when that is over 150 y away).
                    if (g.npc) SnapToSpawn(g_npc_spawns, g.npc, g.pos, far);
                    else if (g.object) SnapToSpawn(g_go_spawns, g.object, g.pos, far);
                }
                if (!g.pos.ok && g.type != GT::Skip && g.type != GT::Level && g.type != GT::Abandon && g.type != GT::Fly
                    && g.type != GT::Train && g.cand.empty())
                    ++nopos;
            }

    g_ok = !g_guides.empty();
    TC_LOG_INFO("playerbot.v2", "[guide] loaded {} guides, {} steps, {} goals ({} era frames, {} ui maps) in {} ms; {} goals without a position, {} map points far from their spawn, {} kill/use hotspots on a spawn, {} quest givers from the quest tables",
                g_guides.size(), steps, goals, g_era.size(), g_assign.size(), GetMSTimeDiffToNow(t0), nopos, far, spots_snapped, resolved);

    if (QueryResult pr = WorldDatabase.Query("SELECT guid, guide, step, enabled FROM scoon_guide_progress"))
        do
        {
            Field* f = pr->Fetch();
            Progress& p = g_prog[f[0].GetUInt64()];
            p.guide = f[1].GetString(); p.step = f[2].GetUInt16(); p.enabled = f[3].GetUInt8() != 0;
        } while (pr->NextRow());
}

void SaveLocked(uint64 guid, Progress const& p)
{
    std::string g = p.guide;
    WorldDatabase.EscapeString(g);
    WorldDatabase.Execute(Trinity::StringFormat("REPLACE INTO scoon_guide_progress (guid, guide, step, enabled) VALUES ({}, '{}', {}, {})",
                                                guid, g, p.step, p.enabled ? 1 : 0).c_str());
}

std::string RaceName(Player const* p)
{
    if (ChrRacesEntry const* r = sChrRacesStore.LookupEntry(p->GetRace()))
        if (r->ClientFileString) return r->ClientFileString;
    return {};
}

uint8 MyFaction(Player const* p) { return p->GetTeam() == ALLIANCE ? 1 : 2; }

bool FilterOk(Player const* p, Filter const& f, std::string const& race)
{
    if (f.class_mask && !(f.class_mask & (1u << p->GetClass()))) return false;
    if (f.faction && f.faction != MyFaction(p)) return false;
    if (!f.races.empty() && std::find(f.races.begin(), f.races.end(), race) == f.races.end()) return false;
    return true;
}

bool CondOk(Player const* p, Cond const& c, GuideDef const& gd, uint16 cur_step)
{
    bool r = true;
    Player* mp = const_cast<Player*>(p);
    switch (c.kind)
    {
        case CK::OnQuest:
            r = false;
            for (uint32 q : c.q) if (p->GetQuestStatus(q) != QUEST_STATUS_NONE && !p->IsQuestRewarded(q)) { r = true; break; }
            break;
        case CK::Complete:
            r = !c.q.empty() && std::all_of(c.q.begin(), c.q.end(), [&](uint32 q) { return p->GetQuestStatus(q) == QUEST_STATUS_COMPLETE || p->IsQuestRewarded(q); });
            break;
        case CK::TurnedIn:
            r = !c.q.empty() && std::all_of(c.q.begin(), c.q.end(), [&](uint32 q) { return p->IsQuestRewarded(q); });
            break;
        case CK::Has: r = p->GetItemCount(c.item, true) >= std::max<uint32>(1, c.n); break;
        case CK::Level:
        {
            uint32 const need = p->GetXPForNextLevel();
            float const lv = float(p->GetLevel()) + (need ? float(p->GetXP()) / float(need) : 0.f);
            r = lv >= float(c.n) + c.frac;
            break;
        }
        case CK::Money: r = p->GetMoney() >= c.n; break;
        case CK::Skill: r = p->HasSkill(c.skill) && p->GetSkillValue(c.skill) >= std::max<uint32>(1, c.n); break;
        case CK::Knows: r = p->HasSpell(c.spell); break;
        case CK::Taxi: r = c.node && mp->m_taxi.IsTaximaskNodeKnown(c.node); break;
        case CK::Zone: r = p->GetZoneId() == c.area; break;
        case CK::Subzone: r = p->GetAreaId() == c.area; break;
        case CK::Rep:
            if (FactionEntry const* fe = sFactionStore.LookupEntry(c.faction)) r = int(p->GetReputationMgr().GetRank(fe)) >= int(c.standing);
            else r = false;
            break;
        case CK::Done:
        {
            auto it = gd.labels.find(c.label);
            r = it != gd.labels.end() && it->second < cur_step;
            break;
        }
        case CK::Available:
            r = false;
            if (!c.q.empty())
                if (Quest const* qt = sObjectMgr->GetQuestTemplate(c.q.front()))
                    r = p->GetQuestStatus(qt->GetQuestId()) == QUEST_STATUS_NONE && !p->IsQuestRewarded(qt->GetQuestId()) && p->CanTakeQuest(qt, false);
            break;
        case CK::Never: r = false; break;
        case CK::Always: default: r = true; break;
    }
    return c.neg ? !r : r;
}

// Goal done by the Player's own state (or skipped as not doable). `marked` = the bot logic reported it done.
bool GoalDone(Player const* p, Goal const& g, bool marked)
{
    if (marked) return true;
    switch (g.type)
    {
        case GT::Accept:
        {
            Quest const* qt = sObjectMgr->GetQuestTemplate(g.quest);
            if (!qt) return true;
            if (p->GetQuestStatus(g.quest) != QUEST_STATUS_NONE || p->IsQuestRewarded(g.quest)) return true;
            if (!g.npc && !g.object) return true;   // started from an item: left to the player
            // Gone gray for this character (no XP worth the walk): skipped, with its kill / turn-in goals (they see the quest
            // missing from the log). Class quests (goal filtered to classes) are always done: they give the class spells and pets.
            if (g.qlvl && !g.only.class_mask && g.qlvl <= Trinity::XP::GetGrayLevel(uint8(p->GetLevel()))) return true;
            // Scoon 2026-12-01: quests a solo character can't do are skipped, with their kill / turn-in goals: dungeon (81), raid (62)
            // and escort (84) quests always, group / elite quests (QuestInfo 1, or more than one suggested player) unless the
            // character's group (companions count) is at least that big.
            {
                uint32 const info = qt->GetQuestInfoID();
                if (info == 62 || info == 81 || info == 84) return true;
                uint32 const need = std::max<uint32>(qt->GetSuggestedPlayers(), info == 1 ? 3u : 1u);
                uint32 const have = p->GetGroup() ? p->GetGroup()->GetMembersCount() : 1u;
                if (need > 1 && have < need) return true;
            }
            // Scoon 2026-12-01: up to 3 levels short of the quest: not done - the view grinds until the level is there (was: skipped).
            if (!p->SatisfyQuestMinLevel(qt, false))
            {
                int32 const min_level = qt->GetClassicMinLevel();
                return !(min_level > 0 && min_level - int32(p->GetLevel()) <= 3);
            }
            return !p->CanTakeQuest(qt, false);
        }
        case GT::Turnin:
            return p->IsQuestRewarded(g.quest) || p->GetQuestStatus(g.quest) == QUEST_STATUS_NONE || p->GetQuestStatus(g.quest) == QUEST_STATUS_FAILED;
        case GT::Work:
        {
            // Scoon 2026-12-01: a "use" goal with no quest is done when idle:guide_follow used the item (it marks the goal), or when
            // the character doesn't have the item to use.
            if (!g.quest && g.t == "use")
                return !g.item || p->GetItemCount(g.item, false) == 0;
            if (!g.quest)
                return !g.item || p->GetItemCount(g.item, false) >= std::max<uint32>(1, g.count);
            QuestStatus const st = p->GetQuestStatus(g.quest);
            if (p->IsQuestRewarded(g.quest) || st == QUEST_STATUS_NONE || st == QUEST_STATUS_COMPLETE || st == QUEST_STATUS_FAILED) return true;
            if (g.oi)
                if (Quest const* qt = sObjectMgr->GetQuestTemplate(g.quest))
                    if (g.oi <= qt->Objectives.size())
                        return p->IsQuestObjectiveComplete(g.quest, qt->Objectives[g.oi - 1].ID);
            return false;
        }
        case GT::Goto:
            if (!g.pos.ok) return true;
            if (p->GetMapId() != g.pos.map) return false;
            return p->GetExactDist2d(g.pos.x, g.pos.y) < 12.f;
        case GT::Train: return false;   // marked by idle:guide_follow at the trainer
        case GT::GetFp: return !g.node || const_cast<Player*>(p)->m_taxi.IsTaximaskNodeKnown(g.node);
        case GT::Fly: return !g.node || !const_cast<Player*>(p)->m_taxi.IsTaximaskNodeKnown(g.node) || p->IsInFlight();
        case GT::SetHome: return g.area && p->m_homebindAreaId == g.area;
        case GT::Abandon: return p->GetQuestStatus(g.quest) == QUEST_STATUS_NONE;
        case GT::Level: return p->GetLevel() >= g.level;
        case GT::Buy:
        {
            // Done when the bags hold enough, or the character can't pay for the rest, or there is no vendor to go to.
            if (!g.item || !g.npc) return true;
            uint32 const want = std::max<uint32>(1, g.count);
            uint32 const have = p->GetItemCount(g.item, false);
            if (have >= want) return true;
            if (ItemTemplate const* it = sObjectMgr->GetItemTemplate(g.item))
                if (uint64(it->GetBuyPrice()) * (want - have) > p->GetMoney()) return true;
            return false;
        }
        case GT::Skip: default: return true;
    }
}

uint32 GoalTimeoutSec(GT t)
{
    switch (t)
    {
        case GT::Accept: case GT::Turnin: return 6 * 60;
        case GT::Goto: return 12 * 60;
        case GT::Train: case GT::GetFp: case GT::Fly: case GT::SetHome: case GT::Buy: return 5 * 60;
        case GT::Work: return 35 * 60;
        case GT::Level: return 120 * 60;
        default: return 60;
    }
}

constexpr uint32 kPickOverLevel = 2;   // PickGuide: a guide whose top level is more than this below the character is outleveled

GuideDef const* PickGuide(Player const* p)
{
    std::string const race = RaceName(p);
    uint8 const fac = MyFaction(p);
    uint32 const lvl = p->GetLevel();
    GuideDef const* best = nullptr;
    int best_score = -1000000;
    for (auto const& [id, gd] : g_guides)
    {
        if (gd.faction && gd.faction != fac) continue;
        if (!gd.races.empty() && std::find(gd.races.begin(), gd.races.end(), race) == gd.races.end()) continue;
        if (gd.min_level > lvl + 1) continue;
        // Strict level cap: a guide the character has outleveled (its top level more than kPickOverLevel below) is never picked; a
        // level 60 was sent back to a starter guide's zone (2026-11-30, a level 60 ran to Durotar). No fitting guide = native questing.
        if (gd.max_level && lvl > gd.max_level + kPickOverLevel) continue;
        int score = gd.max_level >= lvl ? 1000 : -int(lvl - gd.max_level) * 10;
        if (!gd.races.empty()) score += 500;
        score += int(gd.min_level);   // the latest guide this character is in range for
        if (!best || score > best_score) { best = &gd; best_score = score; }
    }
    return best;
}

GuideDef const* NextGuideRaw(Player const* p, GuideDef const& gd)
{
    uint8 const fac = MyFaction(p);
    for (std::string const& n : gd.next)
    {
        auto it = g_guides.find(n);
        if (it != g_guides.end() && (!it->second.faction || it->second.faction == fac)) return &it->second;
    }
    return nullptr;
}

constexpr uint32 kOverLevel = 2;   // a guide whose top level is this far below the character is skipped

// The next guide of the chain the character is not too high for: zones it has outleveled (3x XP) are passed over.
GuideDef const* NextGuide(Player const* p, GuideDef const& gd)
{
    GuideDef const* nx = NextGuideRaw(p, gd);
    for (int hop = 0; nx && hop < 64; ++hop)
    {
        if (!nx->max_level || p->GetLevel() <= nx->max_level + kOverLevel) return nx;
        GuideDef const* after = NextGuideRaw(p, *nx);
        if (!after) return nullptr;   // end of the chain and outleveled too: native questing in a zone that fits the level
        TC_LOG_INFO("playerbot.v2", "[guide] {} (level {}) skips {} (levels {}-{})", p->GetName(), p->GetLevel(), nx->id, nx->min_level, nx->max_level);
        nx = after;
    }
    return nx;
}

void SetStep(uint64 /*guid*/, Progress& pr, uint16 step)
{
    pr.step = step; pr.done_mask = 0; pr.cur_goal = -1; pr.goal_since = 0; ++pr.gen;
    pr.dirty = true;   // saved once at the end of the build (a run of skipped steps is one write)
}

// Saves the progress row when BuildView changed it, whichever way BuildView returns.
struct SaveOnExit
{
    uint64 guid; Progress& pr;
    ~SaveOnExit() { if (pr.dirty) { pr.dirty = false; SaveLocked(guid, pr); } }
};

} // namespace

bool EnsureLoaded()
{
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_loaded) LoadLocked();
    return g_ok;
}

void Reload()
{
    std::lock_guard<std::mutex> lk(g_mx);
    std::unordered_map<uint64, Progress> keep = g_prog;
    LoadLocked();
    for (auto& [g, p] : keep) { p.done_mask = 0; p.cur_goal = -1; ++p.gen; g_prog[g] = p; }
}

namespace
{
struct SelfState
{
    bool roam = false;
    uint8 until_level = 0;
    uint32 until_unix = 0;
    uint32 zone = 0;
    // session
    bool session = false, baseline = false;
    uint32 start_unix = 0;
    uint8 start_level = 0;
    uint32 start_xp = 0;
    uint64 start_money = 0;
    uint32 start_quests = 0;
    uint32 deaths = 0;
    std::vector<uint32> recent_deaths;   // game seconds of the deaths in the last 10 minutes
    bool was_dead = false;
    std::vector<uint32> zones;           // visited, in order
    uint32 bags_full_since = 0;
    uint32 pvp_noted = 0;                // game seconds of the last PvP stop (one per fight)
    // Scoon 2026-12-02: a pause, not a stop. Deaths and a PvP attack pause questing; it comes back on its own after the pause.
    uint32 pause_until = 0;              // game seconds; 0 = not paused
    uint8 resume = 0;                    // what to turn back on: 1 roam (own questing), 2 guide
    std::string pause_why;
    uint32 bags_noted = 0;               // last "bags full" line
    // announcements
    uint8 announce = 1;
    std::string announce_key;
    uint32 announce_at = 0;              // game seconds of the last queued line
    std::vector<std::string> announce_queue;
};
std::mutex g_roam_mx;
std::unordered_map<uint64, SelfState> g_self;

std::string ZoneName(uint32 zone)
{
    if (AreaTableEntry const* a = sAreaTableStore.LookupEntry(zone))
        return a->AreaName[LOCALE_enUS];
    return std::to_string(zone);
}
}

void SetRoam(uint64 guid, bool on)
{
    std::lock_guard<std::mutex> lk(g_roam_mx);
    SelfState& s = g_self[guid];
    s.roam = on;
    if (!on) { s.until_level = 0; s.until_unix = 0; s.zone = 0; }
    s.pause_until = 0; s.resume = 0;   // the player turned it on / off himself: no pause brings it back
}

bool RoamEnabled(uint64 guid)
{
    std::lock_guard<std::mutex> lk(g_roam_mx);
    auto it = g_self.find(guid);
    return it != g_self.end() && it->second.roam;
}

void SetRoamLimits(uint64 guid, uint8 until_level, uint32 until_unix)
{
    std::lock_guard<std::mutex> lk(g_roam_mx);
    SelfState& s = g_self[guid];
    if (until_level) s.until_level = until_level;
    if (until_unix) s.until_unix = until_unix;
}

void SetRoamZone(uint64 guid, uint32 zone_id)
{
    std::lock_guard<std::mutex> lk(g_roam_mx);
    g_self[guid].zone = zone_id;
}

uint32 RoamZone(uint64 guid)
{
    std::lock_guard<std::mutex> lk(g_roam_mx);
    auto it = g_self.find(guid);
    return it != g_self.end() && it->second.roam ? it->second.zone : 0;
}

std::string RoamLimitsText(uint64 guid)
{
    std::lock_guard<std::mutex> lk(g_roam_mx);
    auto it = g_self.find(guid);
    if (it == g_self.end()) return {};
    SelfState const& s = it->second;
    std::string out;
    if (s.until_level) out += Trinity::StringFormat("until level {}", uint32(s.until_level));
    if (s.until_unix)
    {
        uint32 const now = uint32(GameTime::GetGameTime());
        uint32 const left = s.until_unix > now ? s.until_unix - now : 0;
        out += Trinity::StringFormat("{}{}h {}m left", out.empty() ? "" : ", ", left / 3600, (left % 3600) / 60);
    }
    if (s.zone) out += (out.empty() ? "zone " : ", zone ") + ZoneName(s.zone);
    return out;
}

void SelfSessionStart(Player const* p)
{
    if (!p) return;
    std::lock_guard<std::mutex> lk(g_roam_mx);
    SelfState& s = g_self[p->GetGUID().GetCounter()];
    // Scoon 2026-12-01: `self go` after `self stop` goes on with the same session (its summary counts both), and the announce
    // mode the player picked survives a new session.
    if (s.session) return;
    uint8 const announce = s.announce;
    SelfState fresh;
    s = fresh;
    s.announce = announce;
    s.session = true;
    s.start_unix = uint32(GameTime::GetGameTime());
    s.start_level = uint8(p->GetLevel());
    s.start_xp = p->GetXP();
    s.start_money = p->GetMoney();
    s.start_quests = uint32(p->getRewardedQuests().size());
    s.baseline = true;
    s.zones.push_back(p->GetZoneId());
}

std::string SelfSessionEnd(Player const* p)
{
    if (p) ::Playerbot::Craft::Off(p->GetGUID().GetCounter());
    if (p && p->GetSession()) p->GetSession()->SetIdleLogoutBlocked(false);
    if (!p) return {};
    SelfState s;
    {
        std::lock_guard<std::mutex> lk(g_roam_mx);
        auto it = g_self.find(p->GetGUID().GetCounter());
        if (it == g_self.end() || !it->second.session) return {};
        s = it->second;
        g_self.erase(it);
    }
    uint32 const now = uint32(GameTime::GetGameTime());
    uint32 const mins = now > s.start_unix ? (now - s.start_unix) / 60 : 0;
    std::string xp;
    if (uint8(p->GetLevel()) > s.start_level)
        xp = Trinity::StringFormat("level {} -> {}", uint32(s.start_level), uint32(p->GetLevel()));
    else
        xp = Trinity::StringFormat("+{} XP", p->GetXP() >= s.start_xp ? p->GetXP() - s.start_xp : 0);
    int64 const money = int64(p->GetMoney()) - int64(s.start_money);
    uint64 const am = uint64(money < 0 ? -money : money);
    std::string zones;
    for (size_t i = 0; i < s.zones.size() && i < 8; ++i)
        zones += (i ? ", " : "") + ZoneName(s.zones[i]);
    if (s.zones.size() > 8) zones += Trinity::StringFormat(" +{} more", s.zones.size() - 8);
    uint32 const quests_now = uint32(p->getRewardedQuests().size());
    return Trinity::StringFormat("Self-bot session: {}h {}m, {}, {} quests turned in, {} deaths, {}{}g {}s {}c. Zones: {}.",
        mins / 60, mins % 60, xp, quests_now >= s.start_quests ? quests_now - s.start_quests : 0, s.deaths,
        money < 0 ? "-" : "+", am / 10000, (am / 100) % 100, am % 100, zones.empty() ? "-" : zones);
}

// Scoon 2026-12-06: headless self-play state (SelfPlayStart / SelfTick).
namespace
{
std::mutex g_hs_mx;
std::unordered_set<uint64> g_headless_self, g_headless_pending;
}

void SelfTick(Player* p)
{
    if (!SelfDriven(p)) return;
    uint64 const guid = p->GetGUID().GetCounter();
    uint32 const now = uint32(GameTime::GetGameTime());
    // Scoon 2026-12-06: a headless self-play character just in the world: start it as `.playerbot self go` does.
    {
        bool start = false;
        {
            std::lock_guard<std::mutex> lk(g_hs_mx);
            start = g_headless_pending.erase(guid) != 0;
        }
        if (start)
        {
            SetRoam(guid, true);
            std::string const g = Enable(p, "");
            SelfSessionStart(p);
            TC_LOG_INFO("playerbot.v2", "[selfplay] {} started: {}", p->GetName(), g);
        }
    }
    // Scoon 2026-12-01: while it quests (roam or guide on), the client's 30 min idle logout is refused (WorldSession, core part of the
    // patch): the character is busy, the player is just not touching the keyboard.
    p->GetSession()->SetIdleLogoutBlocked(RoamEnabled(guid) || IsEnabled(guid));
    std::string stop;
    uint8 resume_now = 0;
    {
        std::lock_guard<std::mutex> lk(g_roam_mx);
        SelfState& s = g_self[guid];
        if (!s.session)
        {
            // Turned on another way (the add-on's self toggle): the session starts here, questing still off.
            s.session = true;
            s.start_unix = now;
            s.start_level = uint8(p->GetLevel());
            s.start_xp = p->GetXP();
            s.start_money = p->GetMoney();
            s.start_quests = uint32(p->getRewardedQuests().size());
            s.baseline = true;
            s.zones.assign(1, p->GetZoneId());
        }
        // counters
        bool const dead = p->isDead();
        if (dead && !s.was_dead)
        {
            ++s.deaths;
            s.recent_deaths.push_back(now);
        }
        s.was_dead = dead;
        s.recent_deaths.erase(std::remove_if(s.recent_deaths.begin(), s.recent_deaths.end(),
            [&](uint32 t) { return now - t > 600; }), s.recent_deaths.end());
        uint32 const zone = p->GetZoneId();
        if (zone && (s.zones.empty() || s.zones.back() != zone) &&
            std::find(s.zones.begin(), s.zones.end(), zone) == s.zones.end() && s.zones.size() < 64)
            s.zones.push_back(zone);
        bool const bags_full = p->GetFreeInventorySlotCount() == 0;
        if (!bags_full) s.bags_full_since = 0;
        else if (!s.bags_full_since) s.bags_full_since = now;
        // A pause that ran out (alive, out of combat): turn questing back on as it was.
        if (s.pause_until && now >= s.pause_until && p->IsAlive() && !p->IsInCombat())
        {
            s.pause_until = 0;
            resume_now = s.resume;
            s.resume = 0;
            if (resume_now & 1) s.roam = true;
        }

        // guards: only while it plays on its own (questing or a guide)
        bool const questing = s.roam || IsEnabled(guid);
        if (questing)
        {
            Unit* pvp_attacker = nullptr;
            for (Unit* a : p->getAttackers())
                if (a && a != p && a->GetTypeId() == TYPEID_PLAYER && a->ToPlayer()->GetSession() && !a->ToPlayer()->GetSession()->IsBot())
                { pvp_attacker = a; break; }
            // Scoon 2026-12-02: the limits the player set stop questing; deaths and a PvP attack only pause it (it tries again on its
            // own), and full bags no longer stop it at all (the guide stands aside for a vendor trip, greys are thrown out).
            if (s.until_level && p->GetLevel() >= s.until_level)
                stop = Trinity::StringFormat("reached level {}", uint32(s.until_level));
            else if (s.until_unix && now >= s.until_unix)
                stop = "time is up";
            else if (s.recent_deaths.size() >= 3)
            {
                stop = "died 3 times in 10 minutes";
                s.pause_until = now + 300; s.pause_why = "after 3 deaths";
            }
            else if (pvp_attacker && now - s.pvp_noted > 120)
            {
                s.pvp_noted = now;
                stop = Trinity::StringFormat("attacked by player {} (PvP guard: it fights back)", pvp_attacker->GetName());
                s.pause_until = now + 120; s.pause_why = "after the PvP fight";
            }
            if (s.bags_full_since && now - s.bags_full_since >= 600 && (!s.bags_noted || now - s.bags_noted >= 600))
            {
                s.bags_noted = now;
                TC_LOG_INFO("playerbot.v2", "[self_bags] {} bags full for 10 min: vendor trip", p->GetName());
            }
            if (!stop.empty() && s.pause_until)
                s.resume = uint8((s.roam ? 1 : 0) | (IsEnabled(guid) ? 2 : 0));
            if (!stop.empty())
            {
                s.roam = false;
                s.until_level = 0; s.until_unix = 0; s.zone = 0;
                s.recent_deaths.clear();
                s.bags_full_since = 0;
            }
        }
    }
    // Scoon 2026-12-01 (overnight check 2): bags full in the field. A player throws out his cheapest grey junk to keep looting and to
    // take a quest that hands him an item; the self bot sat at full bags (quest 320 refused 12x for no room) until the 10 minute
    // bags-full stop. While it quests, with no free slot: destroy the poor-quality (grey) stack worth the least at a vendor, one every
    // 10 s. Greys only, never quest items.
    if ((RoamEnabled(guid) || IsEnabled(guid)) && p->IsAlive() && !p->IsInCombat() && p->GetFreeInventorySlotCount() == 0)   // last resort: greys are sold on a vendor run first
    {
        static std::unordered_map<uint64, uint32> junk_next;   // world thread only
        uint32& jn = junk_next[guid];
        if (!jn || now >= jn)
        {
            jn = now + 10;
            Item* worst = nullptr;
            uint64 worst_value = ~uint64(0);
            p->ForEachItem(ItemSearchLocation::Inventory, [&](Item* it)
            {
                ItemTemplate const* t = it->GetTemplate();
                if (t && t->GetQuality() == ITEM_QUALITY_POOR && t->GetStartQuest() == 0 && t->GetBonding() != BIND_QUEST)
                {
                    uint64 const value = uint64(t->GetSellPrice()) * it->GetCount();
                    if (value < worst_value) { worst_value = value; worst = it; }
                }
                return ItemSearchCallbackResult::Continue;
            });
            if (worst)
            {
                std::string const name = worst->GetTemplate()->GetName(DEFAULT_LOCALE);
                uint32 const cnt = worst->GetCount();
                TC_LOG_INFO("playerbot.v2", "[self_junk] {} bags full: destroys {} x{} ({} copper)", p->GetName(), name, cnt, worst_value);
                ChatHandler(p->GetSession()).SendSysMessage(Trinity::StringFormat("Self-bot: bags full, threw out {} x{} (grey).", name, cnt));
                p->DestroyItem(worst->GetBagSlot(), worst->GetSlot(), true);
            }
        }
    }

    // Scoon 2026-12-02: a mount item in the bags (bought on the riding errand, or looted) becomes a known mount: its teach spell is
    // learned, or a use-to-ride item's own mount spell, so the bot rides it from the spellbook (best_mount_spell). Needs riding.
    if ((RoamEnabled(guid) || IsEnabled(guid)) && p->IsAlive() && !p->IsInCombat() && p->HasSkill(762))
    {
        static std::unordered_map<uint64, uint32> mount_next;   // world thread only
        uint32& mn = mount_next[guid];
        if (!mn || now >= mn)
        {
            mn = now + 5;
            std::vector<std::pair<Item*, uint32>> learn;   // item, mount spell
            p->ForEachItem(ItemSearchLocation::Inventory, [&](Item* it)
            {
                ItemTemplate const* t = it->GetTemplate();
                if (!t || t->GetClass() != ITEM_CLASS_MISCELLANEOUS || t->GetSubClass() != ITEM_SUBCLASS_MISCELLANEOUS_MOUNT)
                    return ItemSearchCallbackResult::Continue;
                for (ItemEffectEntry const* e : t->Effects)
                {
                    if (!e || e->SpellID <= 0) continue;
                    SpellInfo const* si = sSpellMgr->GetSpellInfo(uint32(e->SpellID), DIFFICULTY_NONE);
                    if (!si) continue;
                    uint32 mount = si->HasAura(SPELL_AURA_MOUNTED) ? si->Id : 0;
                    if (!mount)
                        for (SpellEffectInfo const& se : si->GetEffects())
                            if (se.Effect == SPELL_EFFECT_LEARN_SPELL)
                                if (SpellInfo const* ls = sSpellMgr->GetSpellInfo(se.TriggerSpell, DIFFICULTY_NONE))
                                    if (ls->HasAura(SPELL_AURA_MOUNTED)) { mount = ls->Id; break; }
                    if (mount && !p->HasSpell(mount)) { learn.emplace_back(it, mount); break; }
                }
                return ItemSearchCallbackResult::Continue;
            });
            for (auto const& [it, mount] : learn)
            {
                ItemTemplate const* t = it->GetTemplate();
                bool const use_to_ride = std::any_of(t->Effects.begin(), t->Effects.end(), [&](ItemEffectEntry const* e)
                                                     { return e && uint32(e->SpellID) == mount; });
                TC_LOG_INFO("playerbot.v2", "[self_mount] {} learns mount spell {} from item {}", p->GetName(), mount, t->GetId());
                ChatHandler(p->GetSession()).SendSysMessage(Trinity::StringFormat("Self-bot: learned mount from {}.",
                                                                                  t->GetName(DEFAULT_LOCALE)));
                p->LearnSpell(mount, false);
                if (!use_to_ride) p->DestroyItem(it->GetBagSlot(), it->GetSlot(), true);   // a teach item is spent, as when used
            }
        }
    }

    // Scoon 2026-12-02: craft mode (CraftMode.h), once a second.
    ::Playerbot::Craft::Tick(p);

    // Scoon 2026-12-02: profession ranks. While it quests, a profession trainer within 25 y (towns) teaches it the next rank of a
    // profession it has (Apprentice -> Journeyman -> Expert -> Artisan: the trainer spells that raise the skill cap), when its skill
    // is at the cap and it can pay, as the trainer would (Trainer::TeachSpell checks level, skill and gold). Recipes are left alone.
    if ((RoamEnabled(guid) || IsEnabled(guid)) && p->IsAlive() && !p->IsInCombat())
    {
        static std::unordered_map<uint64, uint32> train_next;   // world thread only
        uint32& tn = train_next[guid];
        if (!tn || now >= tn)
        {
            tn = now + 30;
            std::list<Creature*> near;
            Trinity::AnyUnitInObjectRangeCheck check(p, 25.0f);
            Trinity::CreatureListSearcher<Trinity::AnyUnitInObjectRangeCheck> searcher(p, near, check);
            Cell::VisitGridObjects(p, searcher, 25.0f);
            auto raises_cap = [](uint32 spell_id)
            {
                SpellInfo const* si = sSpellMgr->GetSpellInfo(spell_id, DIFFICULTY_NONE);
                if (!si) return false;
                for (SpellEffectInfo const& e : si->GetEffects())
                {
                    if (e.Effect == SPELL_EFFECT_SKILL_STEP) return true;
                    if (e.Effect == SPELL_EFFECT_LEARN_SPELL)
                        if (SpellInfo const* t = sSpellMgr->GetSpellInfo(e.TriggerSpell, DIFFICULTY_NONE))
                            for (SpellEffectInfo const& te : t->GetEffects())
                                if (te.Effect == SPELL_EFFECT_SKILL_STEP) return true;
                }
                return false;
            };
            for (Creature* npc : near)
            {
                if (!npc || !npc->IsAlive()) continue;
                Trainer::Trainer const* tr = sObjectMgr->GetTrainer(sObjectMgr->GetCreatureDefaultTrainer(npc->GetEntry()));
                if (!tr || tr->GetType() != Trainer::Type::Tradeskill) continue;
                for (Trainer::Spell const& ts : tr->GetSpells())
                {
                    if (!ts.ReqSkillLine || !p->HasSkill(ts.ReqSkillLine) || p->HasSpell(ts.SpellId)) continue;
                    if (p->GetSkillValue(ts.ReqSkillLine) < p->GetMaxSkillValue(ts.ReqSkillLine)) continue;   // not at the cap yet
                    if (ts.ReqSkillRank > p->GetSkillValue(ts.ReqSkillLine) || ts.ReqLevel > p->GetLevel()) continue;
                    if (ts.MoneyCost > p->GetMoney() || !raises_cap(ts.SpellId)) continue;
                    tr->TeachSpell(npc, p, ts.SpellId);
                    TC_LOG_INFO("playerbot.v2", "[self_train] {} learns profession rank spell {} (skill {}) from {}", p->GetName(), ts.SpellId,
                                ts.ReqSkillLine, npc->GetName());
                    ChatHandler(p->GetSession()).SendSysMessage(Trinity::StringFormat("Self-bot: trained the next profession rank at {}.",
                                                                                      npc->GetName()));
                    break;
                }
            }
        }
    }

    // Scoon 2026-12-01: companion gear. While it quests, the self bot's own companions (bots of its account in its group, within 40 y,
    // out of combat) hand it a piece from their bags that is an upgrade it can wear (TradeShop::PickGifts / IsUpgrade, the same pick
    // as their "I've got an upgrade for you" line), one piece every 15 s; idle:equip_upgrade then puts it on. Before, they only said
    // so and waited for a trade the player never opened. Not soulbound pieces (a trade couldn't move those either).
    if ((RoamEnabled(guid) || IsEnabled(guid)) && p->IsAlive() && !p->IsInCombat())
        if (Group* grp = p->GetGroup())
        {
            static std::unordered_map<uint64, uint32> gift_next;   // world thread only
            uint32& next = gift_next[guid];
            if (!next || now >= next)
            {
                next = now + 15;
                bool given = false;
                for (GroupReference const& ref : grp->GetMembers())
                {
                    Player* bot = ref.GetSource();
                    if (given || !bot || bot == p || !bot->GetSession() || !bot->GetSession()->IsBot() || !bot->IsAlive() || bot->IsInCombat()
                        || bot->GetMap() != p->GetMap() || !bot->IsWithinDistInMap(p, 40.0f))
                        continue;
                    if (!::Playerbot::Services::Owners().IsOwner(bot->GetGUID().GetCounter(), p->GetSession()->GetAccountId(), guid))
                        continue;
                    for (Item* it : ::Playerbot::TradeShop::PickGifts(bot, p, "stuff"))
                    {
                        ItemTemplate const* t = it ? it->GetTemplate() : nullptr;
                        if (!t || it->IsSoulBound() || !::Playerbot::TradeShop::IsUpgrade(p, t) || p->CanUseItem(t) != EQUIP_ERR_OK) continue;
                        ItemPosCountVec dest;
                        if (p->CanStoreItem(NULL_BAG, NULL_SLOT, dest, it, false) != EQUIP_ERR_OK) continue;
                        std::string const name = t->GetName(DEFAULT_LOCALE);
                        it->SetGiftCreator(bot->GetGUID());
                        bot->MoveItemFromInventory(it->GetBagSlot(), it->GetSlot(), true);
                        p->MoveItemToInventory(dest, it, true, true);
                        CharacterDatabaseTransaction trans = CharacterDatabase.BeginTransaction();
                        bot->SaveInventoryAndGoldToDB(trans);
                        p->SaveInventoryAndGoldToDB(trans);
                        CharacterDatabase.CommitTransaction(trans);
                        TC_LOG_INFO("playerbot.v2", "[self_gift] {} gives {} {} ({}): an upgrade for it", bot->GetName(), p->GetName(), t->GetId(), name);
                        ChatHandler(p->GetSession()).SendSysMessage(Trinity::StringFormat("Self-bot: {} gave you {} (an upgrade).", bot->GetName(), name));
                        given = true;
                        break;
                    }
                }
            }
        }
    // Queued announcements (SelfAnnounce runs on a bot worker; chat goes out here, on the world thread).
    std::vector<std::string> lines;
    uint8 mode = 0;
    {
        std::lock_guard<std::mutex> lk(g_roam_mx);
        auto it = g_self.find(guid);
        if (it != g_self.end())
        {
            lines.swap(it->second.announce_queue);
            mode = it->second.announce;
        }
    }
    for (std::string const& line : lines)
    {
        Group* grp = p->GetGroup();
        if (mode == 2 && grp)
            ::Playerbot::BotLanguage::GroupChat(p, grp, grp->IsLeader(p->GetGUID()) ? CHAT_MSG_PARTY_LEADER : CHAT_MSG_PARTY, line,
                                                grp->GetMemberGroup(p->GetGUID()));
        else if (mode)
            ChatHandler(p->GetSession()).SendSysMessage("Self-bot doing: " + line);
    }
    if (resume_now)
    {
        if (resume_now & 2) Enable(p, "");
        TC_LOG_INFO("playerbot.v2", "[self_resume] {} questing back on", p->GetName());
        ChatHandler(p->GetSession()).SendSysMessage("Self-bot: pause over, questing again.");
    }
    if (stop.empty()) return;
    bool const had_guide = IsEnabled(guid);
    if (had_guide) Disable(p);
    uint32 pause_left = 0;
    {
        std::lock_guard<std::mutex> lk(g_roam_mx);
        auto it = g_self.find(guid);
        if (it != g_self.end() && it->second.pause_until) pause_left = it->second.pause_until - now;
    }
    if (pause_left)
    {
        TC_LOG_INFO("playerbot.v2", "[self_pause] {} questing paused {} s: {}", p->GetName(), pause_left, stop);
        ChatHandler(p->GetSession()).SendSysMessage(Trinity::StringFormat(
            "Self-bot: questing paused - {}. It goes on by itself in {} min (`.playerbot self stop` to stop it for good).", stop,
            (pause_left + 59) / 60));
        return;
    }
    TC_LOG_INFO("playerbot.v2", "[self_stop] {} questing off: {}", p->GetName(), stop);
    ChatHandler(p->GetSession()).SendSysMessage(Trinity::StringFormat(
        "Self-bot: questing stopped - {}. It fights and follows only now. `.playerbot self quest on`{} to go on.",
        stop, had_guide ? " or `.playerbot self guide on`" : ""));
}

void SetAnnounce(uint64 guid, uint8 mode)
{
    std::lock_guard<std::mutex> lk(g_roam_mx);
    SelfState& s = g_self[guid];
    s.announce = mode;
    s.announce_key.clear();
}

uint8 AnnounceMode(uint64 guid)
{
    std::lock_guard<std::mutex> lk(g_roam_mx);
    auto it = g_self.find(guid);
    return it != g_self.end() ? it->second.announce : 1;
}

namespace
{
std::string QuestTitle(uint32 q)
{
    if (Quest const* qt = sObjectMgr->GetQuestTemplate(q))
        return "\"" + qt->GetLogTitle() + "\"";
    return Trinity::StringFormat("quest {}", q);
}

// What a fired rule means, as a short line and a key (the line is said only when the key changes).
bool DescribeRule(BotSnapshot const& s, std::string const& rule, std::string& key, std::string& text)
{
    auto has = [&](char const* part) { return rule.find(part) != std::string::npos; };
    GuideView const& gv = s.guide;
    // Scoon 2026-12-01: the guide's rule reports the act it fired (idle:guide_accept, guide_turnin, guide_work_kill, ...), not
    // idle:guide_follow, so match any guide_ name: no guide step was ever announced.
    if (has("guide_") && gv.active)
    {
        key = Trinity::StringFormat("g:{}:{}:{}", gv.gen, gv.step, uint32(gv.goal));
        switch (gv.act)
        {
            case GuideAct::Accept: text = "picking up " + QuestTitle(gv.quest); break;
            case GuideAct::Turnin: text = "turning in " + QuestTitle(gv.quest); break;
            case GuideAct::Work:   text = "working on " + QuestTitle(gv.quest); break;
            case GuideAct::Goto:   text = Trinity::StringFormat("guide step {}: heading to the next stop", gv.step + 1); break;
            case GuideAct::Train:  text = "visiting the class trainer"; break;
            case GuideAct::GetFp:  text = "learning the flight path here"; break;
            case GuideAct::Fly:    text = "taking a flight"; break;
            case GuideAct::SetHome: text = "setting my hearthstone here"; break;
            case GuideAct::Abandon: text = "dropping " + QuestTitle(gv.quest); break;
            case GuideAct::Grind:  text = "grinding to the next level"; break;
            case GuideAct::Buy:    text = "buying quest materials"; break;
            default: return false;
        }
        return true;
    }
    if (has("vendor") || has("critical_repair") || has("bags_full") || has("capital_bag_run"))
    { key = "vendor"; text = "going to a vendor to sell and repair"; return true; }
    if (has("mail")) { key = "mail"; text = "checking the mailbox"; return true; }
    if (has("homebind") || has("innkeeper_rebind")) { key = "inn"; text = "setting my hearthstone at the inn"; return true; }
    if (has("taxi")) { key = "taxi"; text = "learning a flight path"; return true; }
    if (has("transport_ride")) { key = "boat"; text = "riding a boat / zeppelin"; return true; }
    if (has("gather")) { key = "gather"; text = "gathering"; return true; }
    if (has("trainer")) { key = "trainer"; text = "visiting the class trainer"; return true; }
    if (has("autoact") || has("quest") || has("walk_") || has("travel") || has("wander") || has("hub") || has("relocat"))
    {
        auto const& ql = s.quest_log;
        if (ql.objective_is_relocation)
        {
            key = "reloc:" + s.self_dest;
            text = s.self_dest.empty() ? std::string("travelling to a zone that fits my level") : "travelling to " + s.self_dest + " to quest";
            return true;
        }
        if (ql.current_quest_id)
        {
            bool const turnin = has("turnin");
            key = Trinity::StringFormat("q:{}:{}", ql.current_quest_id, turnin ? 1 : 0);
            text = (turnin ? "turning in " : "working on ") + QuestTitle(ql.current_quest_id);
            return true;
        }
        if (has("hub") || has("wander"))
        { key = "hub"; text = "looking for quests nearby"; return true; }
    }
    return false;
}
}

void SelfAnnounce(BotSnapshot const& s, std::string const& rule)
{
    if (!s.self_bot || s.vitals.in_combat) return;
    std::string key, text;
    if (!DescribeRule(s, rule, key, text)) return;
    uint64 const guid = s.guid.GetCounter();
    uint32 const now = uint32(GameTime::GetGameTime());
    std::lock_guard<std::mutex> lk(g_roam_mx);
    auto it = g_self.find(guid);
    if (it == g_self.end() || !it->second.session || !it->second.announce) return;
    SelfState& st = it->second;
    if (key == st.announce_key) return;
    if (now - st.announce_at < 5 && !st.announce_queue.empty()) return;   // a burst of rule changes: the first line stands
    st.announce_key = key;
    st.announce_at = now;
    if (st.announce_queue.size() >= 3) st.announce_queue.erase(st.announce_queue.begin());
    st.announce_queue.push_back(text);
}

bool IsQuestTargetMob(BotSnapshot const& s, uint32 creature_entry)
{
    if (!creature_entry) return false;
    for (auto const& q : s.quest_log.quests)
    {
        if (q.state == 1 || q.unachievable) continue;
        for (auto const& o : q.objectives)
        {
            if (o.amount > 0 && o.progress >= o.amount) continue;
            if (o.type == QUEST_OBJECTIVE_MONSTER)
            {
                if (uint32(o.object_id) == creature_entry) return true;
                for (uint32 a : o.credit_alias_entries)
                    if (a == creature_entry) return true;
            }
            else if (o.type == QUEST_OBJECTIVE_ITEM && o.object_id > 0)
            {
                uint32 const item = uint32(o.object_id);
                if (QuestItemDropsFromCreature(item, creature_entry)) return true;
                if (std::vector<uint32> const* drops = sObjectMgr->GetCreatureQuestItemList(creature_entry, DIFFICULTY_NONE))
                    if (std::find(drops->begin(), drops->end(), item) != drops->end()) return true;
            }
        }
    }
    return false;
}

// ---- Scoon 2026-12-13: finding the quest mobs (200 y live scan, then the spawn table) ----
namespace
{
// Is `entry` a creature the quest `quest` still needs (a kill, or a drop it still needs)? quest 0 = any quest in the log.
bool QuestWantsCreature(BotSnapshot const& s, uint32 quest, uint32 entry)
{
    for (auto const& q : s.quest_log.quests)
    {
        if (quest && q.quest_id != quest) continue;
        if (q.state == 1 || q.unachievable) continue;
        for (auto const& o : q.objectives)
        {
            if (o.amount > 0 && o.progress >= o.amount) continue;
            if (o.type == QUEST_OBJECTIVE_MONSTER)
            {
                if (uint32(o.object_id) == entry) return true;
                for (uint32 a : o.credit_alias_entries) if (a == entry) return true;
            }
            else if (o.type == QUEST_OBJECTIVE_ITEM && o.object_id > 0)
            {
                uint32 const item = uint32(o.object_id);
                if (QuestItemDropsFromCreature(item, entry)) return true;
                if (std::vector<uint32> const* drops = sObjectMgr->GetCreatureQuestItemList(entry, DIFFICULTY_NONE))
                    if (std::find(drops->begin(), drops->end(), item) != drops->end()) return true;
            }
        }
    }
    return false;
}

// The entries the quest still needs as kills or (known) drops. Drops only through the creature quest-item lists (cheap).
std::vector<uint32> WantedEntries(BotSnapshot const& s, uint32 quest, std::vector<uint32>* go_out = nullptr)
{
    std::vector<uint32> out;
    // The objective index (QuestObjectiveLocations): every creature that is the target or drops the item, every object to use / loot.
    for (auto const& q : s.quest_log.quests)
    {
        if (quest && q.quest_id != quest) continue;
        if (q.state == 1 || q.unachievable) continue;
        for (auto const& o : q.objectives)
        {
            if (o.amount > 0 && o.progress >= o.amount) continue;
            if (ObjectiveLocationSet const* ls = FindQuestObjectiveLocations(q.quest_id, o.id))
            {
                out.insert(out.end(), ls->creature_sources.begin(), ls->creature_sources.end());
                if (go_out) go_out->insert(go_out->end(), ls->go_sources.begin(), ls->go_sources.end());
            }
            if (go_out && o.type == QUEST_OBJECTIVE_GAMEOBJECT && o.object_id > 0) go_out->push_back(uint32(o.object_id));
        }
    }
    if (go_out)
    {
        std::sort(go_out->begin(), go_out->end());
        go_out->erase(std::unique(go_out->begin(), go_out->end()), go_out->end());
    }
    for (auto const& q : s.quest_log.quests)
    {
        if (quest && q.quest_id != quest) continue;
        if (q.state == 1 || q.unachievable) continue;
        for (auto const& o : q.objectives)
        {
            if (o.amount > 0 && o.progress >= o.amount) continue;
            if (o.type == QUEST_OBJECTIVE_MONSTER && o.object_id > 0)
            {
                out.push_back(uint32(o.object_id));
                for (uint32 a : o.credit_alias_entries) out.push_back(a);
            }
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::mutex g_spawn_mx;
std::unordered_map<uint32, std::vector<std::array<float, 7>>> g_spawns_by_entry;      // entry -> (map, x, y, z, phase flags, id, group)
std::unordered_map<uint32, std::vector<std::array<float, 7>>> g_go_spawns_by_entry;   // same for game objects
std::unordered_map<uint64, std::vector<std::pair<std::array<float, 2>, uint32>>> g_searched;   // guid -> (x,y), until (game s)

// Scoon 2026-12-13: a spawn this character's phase shows. Zephras Isle phases by faction: the other side's copy of a quest giver
// stood in the cache too, and the turn-in walk went for a spot the bot can't see or reach (Wet ran back and forth below a cliff).
bool SpawnPhaseOk(Player const* p, std::array<float, 7> const& sp)
{
    if (sp[4] == 0.f && sp[5] == 0.f && sp[6] == 0.f) return true;
    return PhasingHandler::InDbPhaseShift(p, uint8(sp[4]), uint16(sp[5]), uint32(sp[6]));
}

// Scoon 2026-12-13: one index, entry -> spawns, built in a single walk over the creature and GO tables on first use (under g_spawn_mx).
// It was a full walk of GetAllCreatureData per new entry; LogPick asks for a dozen entries at once, and Wet's first snapshot with a
// full quest log took 85-115 ms. Entries without spawns get the shared empty list.
bool g_spawn_index_built = false;
std::vector<std::array<float, 7>> const g_no_spawns;

void BuildSpawnIndex()   // g_spawn_mx held
{
    if (g_spawn_index_built) return;
    g_spawn_index_built = true;
    uint32 const t0 = getMSTime();
    for (auto const& [spawn_id, data] : sObjectMgr->GetAllCreatureData())
        g_spawns_by_entry[data.id].push_back({ float(data.mapId), data.spawnPoint.GetPositionX(), data.spawnPoint.GetPositionY(),
                                               data.spawnPoint.GetPositionZ(), float(data.phaseUseFlags), float(data.phaseId), float(data.phaseGroup) });
    for (auto const& [spawn_id, data] : sObjectMgr->GetAllGameObjectData())
        g_go_spawns_by_entry[data.id].push_back({ float(data.mapId), data.spawnPoint.GetPositionX(), data.spawnPoint.GetPositionY(),
                                                  data.spawnPoint.GetPositionZ(), float(data.phaseUseFlags), float(data.phaseId), float(data.phaseGroup) });
    TC_LOG_INFO("playerbot.v2", "[guide] spawn index: {} creature entries, {} object entries in {} ms", g_spawns_by_entry.size(),
                g_go_spawns_by_entry.size(), GetMSTimeDiffToNow(t0));
}

std::vector<std::array<float, 7>> const& SpawnsOf(uint32 entry)   // g_spawn_mx held
{
    BuildSpawnIndex();
    auto it = g_spawns_by_entry.find(entry);
    return it != g_spawns_by_entry.end() ? it->second : g_no_spawns;
}

std::vector<std::array<float, 7>> const& GoSpawnsOf(uint32 entry)   // g_spawn_mx held
{
    BuildSpawnIndex();
    auto it = g_go_spawns_by_entry.find(entry);
    return it != g_go_spawns_by_entry.end() ? it->second : g_no_spawns;
}

bool Searched(uint64 guid, float x, float y, uint32 now)
{
    auto it = g_searched.find(guid);
    if (it == g_searched.end()) return false;
    auto& v = it->second;
    v.erase(std::remove_if(v.begin(), v.end(), [&](auto const& e) { return e.second <= now; }), v.end());
    for (auto const& e : v)
        if ((e.first[0] - x) * (e.first[0] - x) + (e.first[1] - y) * (e.first[1] - y) < 100.f * 100.f) return true;   // 100 y round the spot it looked from
    return false;
}

// Scoon 2026-12-13: per-bot caches for LogPick and FindQuestMobs. Snapshots build every 100-600 ms per bot (tier period) on the map
// threads; the quest log pick and the 200 y scans only need doing every ~2 s, or at once when something they depend on changed.
// Keyed by the bot's guid counter, under g_scan_mx (snapshots of bots on different maps build on different threads), swept of bots
// not seen for 2 minutes so logged-out bots don't pile up.
constexpr uint32 kGuideScanMs = 2000;

struct LogBest { bool ok = false; float d = 0.f; GuideAct act = GuideAct::None; uint32 quest = 0, npc = 0, object = 0; float x = 0, y = 0, z = 0; };

struct LogPickCache
{
    uint32 at_ms = 0, used_ms = 0;
    uint64 sig = 0;                  // QuestLogSig when picked
    LogBest best;
};

struct MobScanCache
{
    uint32 at_ms = 0, used_ms = 0;
    uint32 quest = 0, map = 0;
    ObjectGuid qt_guid; uint32 qt_entry = 0;
    ObjectGuid qo_guid; uint32 qo_entry = 0;
    bool qs_set = false; float qs_x = 0.f, qs_y = 0.f, qs_z = 0.f; uint32 qs_entry = 0;
};

struct PerfNote { uint32 at_ms = 0, used_ms = 0, n = 0, max_view = 0, max_log = 0, max_mobs = 0; };

std::mutex g_scan_mx;
std::unordered_map<uint64, LogPickCache> g_log_pick;
std::unordered_map<uint64, MobScanCache> g_mob_scan;
std::unordered_map<uint64, PerfNote> g_perf_note;
uint32 g_scan_swept_ms = 0;

void SweepScanCachesLocked(uint32 now_ms)   // g_scan_mx held
{
    if (g_scan_swept_ms && getMSTimeDiff(g_scan_swept_ms, now_ms) < 60 * IN_MILLISECONDS) return;
    g_scan_swept_ms = now_ms ? now_ms : 1;
    auto sweep = [&](auto& m)
    {
        for (auto it = m.begin(); it != m.end();)
            it = getMSTimeDiff(it->second.used_ms, now_ms) > 120 * IN_MILLISECONDS ? m.erase(it) : std::next(it);
    };
    sweep(g_log_pick);
    sweep(g_mob_scan);
    sweep(g_perf_note);
}

// What LogPick's choice depends on in the snapshot: quest ids, states, flags, objective progress, plus the map and the level.
uint64 QuestLogSig(BotSnapshot const& s, uint32 map, uint32 level)
{
    uint64 h = 1469598103934665603ull;
    auto mix = [&](uint64 v) { h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2); };
    mix(map); mix(level);
    for (auto const& q : s.quest_log.quests)
    {
        mix(q.quest_id); mix(q.state); mix(q.flags); mix(q.unachievable);
        for (auto const& o : q.objectives) { mix(o.id); mix(uint32(o.progress)); }
    }
    return h;
}
} // namespace

void QuestSpawnSearched(uint64 guid, float x, float y)
{
    {
        std::lock_guard<std::mutex> lk(g_spawn_mx);
        g_searched[guid].push_back({ std::array<float, 2>{ x, y }, uint32(GameTime::GetGameTime()) + 180 });
    }
    std::lock_guard<std::mutex> lk(g_scan_mx);   // Scoon 2026-12-13: the cached spawn point may be one just searched: pick again
    g_mob_scan.erase(guid);
}

// ---- Scoon 2026-12-13: engagement (HonorBuddy style). The bot commits to ONE target (quest mob or quest object) and keeps it until
// it is dead / used, or the watchdog blacklists it: no 3 y of progress toward it for 15 s out of combat, or 10 s in pull reach
// (8 y) without the mob coming. Candidates are checked on the navmesh before the commit: a mob across a cliff, on a ledge or in a
// building with no way in is blacklisted at once. Blacklisted targets are left alone for 3 minutes. This ends the back and forth of
// re-picking the nearest mob every scan (two mobs at the same distance, one of them unreachable: attack_start 28 y away, forever).
namespace {
struct EngageState
{
    uint32 quest = 0, map = 0;
    ObjectGuid target;
    bool is_go = false;
    uint32 entry = 0;
    uint32 picked_ms = 0, progress_ms = 0, inrange_ms = 0;
    float best = 0.f;
};
std::unordered_map<uint64, EngageState> g_engage;                                        // under g_scan_mx
std::unordered_map<uint64, std::unordered_map<ObjectGuid, uint32>> g_engage_bl;          // bot -> target -> until (ms), under g_scan_mx
// Scoon 2026-12-13: the quest-log pick sticks to its quest (another one must be 150 y nearer, or a turn-in), and turn-in spots the
// navmesh can't reach are skipped for 10 minutes. Both under g_scan_mx.
struct LogCommit { uint32 quest = 0; bool turnin = false; };
std::unordered_map<uint64, LogCommit> g_log_commit;
struct BadSpot { float x, y; uint32 until; };
std::unordered_map<uint64, std::vector<BadSpot>> g_turnin_bad;   // bot -> spot, until (game s)
std::unordered_map<uint64, uint32> g_engage_steer;   // bot -> getMSTime the guide rule last walked to / attacked its target
constexpr uint32 kEngageBlacklistMs = 180000u;
constexpr uint32 kEngageStallMs     = 15000u;
constexpr uint32 kEngagePullMs      = 10000u;

bool EngageBlacklistedLocked(uint64 guid, ObjectGuid t, uint32 now_ms)
{
    auto it = g_engage_bl.find(guid);
    if (it == g_engage_bl.end()) return false;
    auto b = it->second.find(t);
    if (b == it->second.end()) return false;
    if (int32(b->second - now_ms) <= 0) { it->second.erase(b); return false; }
    return true;
}

void EngageBlacklist(Player const* p, ObjectGuid t, uint32 entry, uint32 now_ms, char const* why)
{
    uint64 const guid = p->GetGUID().GetCounter();
    {
        std::lock_guard<std::mutex> lk(g_scan_mx);
        auto& bl = g_engage_bl[guid];
        if (bl.size() > 32)
            for (auto it = bl.begin(); it != bl.end();)
                it = int32(it->second - now_ms) <= 0 ? bl.erase(it) : std::next(it);
        bl[t] = now_ms + kEngageBlacklistMs;
        auto it = g_engage.find(guid);
        if (it != g_engage.end() && it->second.target == t) it->second.target.Clear();
        g_mob_scan.erase(guid);
    }
    TC_LOG_INFO("playerbot.v2", "[guide_engage] {} blacklists {} {} for 3 min: {}", p->GetName(), t.IsGameObject() ? "object" : "mob", entry, why);
}

// The navmesh reaches (x, y, z): a full path whose end is within 6 y of it, and not a long way round (a ledge seen from below).
// Only answers "no" when it can tell: within 150 y (further off the end's tiles may not be loaded, and the path budget runs out), with
// the bot itself on the navmesh (swimming, falling, on a boat: the start fails, not the target). Anything else counts as reachable;
// the watchdog and WalkTo's no-progress check catch what this lets through.
bool Reachable(Player const* p, float x, float y, float z, float* len_out = nullptr)
{
    float const straight = p->GetExactDist(x, y, z);
    if (len_out) *len_out = straight;
    if (straight > 150.f || p->IsInWater() || p->IsFalling() || p->GetTransport() || p->IsFlying()) return true;
    PathGenerator path(p);
    if (!BotMovement::SehSafeCalculatePath(path, x, y, z)) return true;   // the guarded call failed (tile streaming): can't tell
    uint32 const type = path.GetPathType();
    if (type & (PATHFIND_NOT_USING_PATH | PATHFIND_FARFROMPOLY_START)) return true;   // no navmesh here / the bot is off it
    if (type & (PATHFIND_NOPATH | PATHFIND_INCOMPLETE)) return false;
    auto const& pts = path.GetPath();
    if (pts.size() < 2) return straight < 6.f;
    G3D::Vector3 const& e = pts.back();
    // In 2D within 6 y, and z within 15 (a mob hovering over the mesh, a box on a cart).
    if ((e.x - x) * (e.x - x) + (e.y - y) * (e.y - y) > 6.f * 6.f || std::fabs(e.z - z) > 15.f) return false;
    float len = 0.f;
    for (size_t k = 1; k < pts.size(); ++k) len += (pts[k] - pts[k - 1]).length();
    if (len > straight * 2.2f + 30.f) return false;
    if (len_out) *len_out = len;
    return true;
}
} // namespace

void NoteEngageSteer(uint64 guid)
{
    std::lock_guard<std::mutex> lk(g_scan_mx);
    g_engage_steer[guid] = getMSTime();
}

bool EngageBlacklisted(uint64 guid, ObjectGuid t)
{
    std::lock_guard<std::mutex> lk(g_scan_mx);
    return EngageBlacklistedLocked(guid, t, getMSTime());
}

// Scoon 2026-12-13: death handling for the guide. Karrz's State_Dead does the release, the corpse run and the spirit healer
// fallback (no 5 y of progress in 30 s at level 1-10, 90 s to 30); the guide stands aside meanwhile. Kept per character: whether it is
// dead, the last GameTime ms it was seen dead (the guide rule's own give-up clocks restart past it), and where it died, so the quest
// mob pick avoids that spot for 5 minutes after the revival, and the bot rests to 80 % first for 3 minutes.
namespace {
struct DeathMark
{
    bool dead = false, ghost = false;
    uint32 dead_ms = 0;          // GameTime ms of the last dead tick (0 = never)
    uint32 died = 0;             // game s of the death
    uint32 revived = 0;          // game s of the revival (0 = not yet)
    uint32 map = 0;
    float x = 0.f, y = 0.f, z = 0.f;
};
std::mutex g_death_mx;
std::unordered_map<uint64, DeathMark> g_death;
constexpr uint32 kDeathAvoidSec = 300;     // quest mobs near the death spot are avoided this long after the revival
constexpr float  kDeathAvoidY = 25.f;
constexpr uint32 kDeathRestSec = 180;      // rest to 80 % HP / 60 % mana this long after the revival

// World thread, from BuildView: the death / ghost / revival edges, logged with [guide_death].
void NoteLife(Player const* p, uint64 guid)
{
    bool const dead = !p->IsAlive();
    bool const ghost = p->HasPlayerFlag(PLAYER_FLAGS_GHOST);
    uint32 const now_s = uint32(GameTime::GetGameTime());
    uint32 const now_ms = GameTime::GetGameTimeMS();
    std::lock_guard<std::mutex> lk(g_death_mx);
    DeathMark& d = g_death[guid];
    if (dead)
    {
        if (!d.dead)
        {
            d.dead = true; d.ghost = ghost; d.died = now_s; d.revived = 0;
            // The death spot: the corpse when it is a ghost already (logged in dead), else where it lies.
            WorldLocation const at = ghost && p->HasCorpse() ? p->GetCorpseLocation() : WorldLocation(p->GetMapId(), p->GetPosition());
            d.map = at.GetMapId(); d.x = at.GetPositionX(); d.y = at.GetPositionY(); d.z = at.GetPositionZ();
            TC_LOG_INFO("playerbot.v2", "[guide_death] {} died at ({:.1f},{:.1f},{:.1f}) map {}: guide paused, the bot's dead state "
                        "releases and runs to the corpse", p->GetName(), d.x, d.y, d.z, d.map);
        }
        else if (ghost && !d.ghost)
        {
            d.ghost = true;
            WorldLocation const corpse = p->GetCorpseLocation();
            float const cd = p->HasCorpse() && corpse.GetMapId() == p->GetMapId()
                           ? p->GetExactDist2d(corpse.GetPositionX(), corpse.GetPositionY()) : -1.f;
            TC_LOG_INFO("playerbot.v2", "[guide_death] {} released: ghost at ({:.1f},{:.1f}) map {}, corpse {:.0f} y away{}",
                        p->GetName(), p->GetPositionX(), p->GetPositionY(), p->GetMapId(), cd, cd < 0.f ? " (another map)" : "");
        }
        d.dead_ms = now_ms | 1u;
        return;
    }
    if (d.dead)
    {
        d.dead = false; d.ghost = false; d.revived = now_s; d.dead_ms = now_ms | 1u;
        float const dd = p->GetMapId() == d.map ? p->GetExactDist2d(d.x, d.y) : -1.f;
        TC_LOG_INFO("playerbot.v2", "[guide_death] {} revived{} at ({:.1f},{:.1f}) map {} hp {:.0f}% after {} s, {:.0f} y from the death "
                    "spot: rests first, quest mobs within {:.0f} y of it avoided for {} s",
                    p->GetName(), p->HasAura(15007 /*Resurrection Sickness*/) ? " by the spirit healer" : "", p->GetPositionX(),
                    p->GetPositionY(), p->GetMapId(), p->GetHealthPct(), now_s - d.died, dd, kDeathAvoidY, kDeathAvoidSec);
    }
}

// Under g_death_mx: true when (x, y) on `map` is near this character's recent death spot.
bool NearDeathSpot(DeathMark const& d, uint32 now_s, uint32 map, float x, float y)
{
    if (!d.revived || now_s - d.revived > kDeathAvoidSec || map != d.map) return false;
    return (x - d.x) * (x - d.x) + (y - d.y) * (y - d.y) <= kDeathAvoidY * kDeathAvoidY;
}
}

uint32 LastDeadMs(uint64 guid)
{
    std::lock_guard<std::mutex> lk(g_death_mx);
    auto it = g_death.find(guid);
    return it == g_death.end() ? 0u : it->second.dead_ms;
}

void LogGaveUp(uint64 guid, uint32 quest)
{
    {
        std::lock_guard<std::mutex> lk(g_mx);
        NoteGaveUp(guid, quest, uint32(GameTime::GetGameTime()));
    }
    std::lock_guard<std::mutex> lk(g_scan_mx);   // Scoon 2026-12-13: the cached pick may be the quest just given up: pick again
    g_log_pick.erase(guid);
}

void LogPick(Player const* p, BotSnapshot const& s, GuideView& out)
{
    if (!p || !out.active || out.errand || p->IsInFlight() || !p->IsInWorld() || p->GetMap()->Instanceable()) return;
    if (!p->IsAlive()) return;   // Scoon 2026-12-13: dead or a ghost: the corpse run (State_Dead) drives, the quest log waits
    bool const town =out.act == GuideAct::Accept || out.act == GuideAct::Turnin || out.act == GuideAct::Train || out.act == GuideAct::SetHome
                   || out.act == GuideAct::GetFp || out.act == GuideAct::Buy || out.act == GuideAct::Fly;
    if (town && (!out.has_pos || (out.map == p->GetMapId() && p->GetExactDist2d(out.x, out.y) < 120.f))) return;
    uint64 const guid = p->GetGUID().GetCounter();
    uint32 const now = uint32(GameTime::GetGameTime());
    uint32 const map = p->GetMapId();
    using Best = LogBest;
    Best best;
    // Scoon 2026-12-13: the pick is redone every ~2 s, or at once when the quest log (or map / level) changed or a quest was given up
    // (LogGaveUp drops the cache); in between the last pick is applied again.
    uint32 const now_ms = getMSTime();
    uint64 const sig = QuestLogSig(s, map, p->GetLevel());
    bool cached = false;
    {
        std::lock_guard<std::mutex> lk(g_scan_mx);
        SweepScanCachesLocked(now_ms);
        auto it = g_log_pick.find(guid);
        if (it != g_log_pick.end() && it->second.sig == sig && getMSTimeDiff(it->second.at_ms, now_ms) < kGuideScanMs)
        {
            best = it->second.best;
            it->second.used_ms = now_ms;
            cached = true;
        }
    }
    if (!cached)
    {
    std::unordered_map<uint32, uint32> gave;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_gaveup.find(guid);
        if (it != g_gaveup.end()) gave = it->second;
    }
    std::vector<BadSpot> bad;
    LogCommit commit;
    {
        std::lock_guard<std::mutex> lk(g_scan_mx);
        if (auto it = g_turnin_bad.find(guid); it != g_turnin_bad.end())
        {
            auto& v = it->second;
            v.erase(std::remove_if(v.begin(), v.end(), [&](BadSpot const& b) { return b.until <= now; }), v.end());
            bad = v;
        }
        if (auto it = g_log_commit.find(guid); it != g_log_commit.end()) commit = it->second;
    }
    Best kept;   // the committed quest's own best this pick
    {
    std::lock_guard<std::mutex> lk(g_spawn_mx);
    auto nearest = [&](std::vector<std::array<float, 7>> const& v, float& d, std::array<float, 7>& at)
    {
        bool found = false;
        for (auto const& sp : v)
        {
            if (uint32(sp[0]) != map || !SpawnPhaseOk(p, sp)) continue;
            bool is_bad = false;
            for (auto const& b : bad)
                if (std::fabs(b.x - sp[1]) < 3.f && std::fabs(b.y - sp[2]) < 3.f) { is_bad = true; break; }
            if (is_bad) continue;
            float const dd = p->GetExactDist2d(sp[1], sp[2]);
            if (dd > 2000.f) continue;
            if (!found || dd < d) { d = dd; at = sp; found = true; }
        }
        return found;
    };
    for (auto const& q : s.quest_log.quests)
    {
        if (q.unachievable || (q.flags & 0x38)) continue;   // dungeon / raid / group
        if (auto g = gave.find(q.quest_id); g != gave.end() && now < g->second) continue;
        if (q.state == 1)
        {
            for (auto const& [qid, entry] : sObjectMgr->GetCreatureQuestInvolvedRelationReverseBounds(q.quest_id))
            {
                float d = 0.f; std::array<float, 7> at{};
                if (!nearest(SpawnsOf(entry), d, at)) continue;
                d -= 150.f;   // turn-ins first
                if (q.quest_id == commit.quest && (!kept.ok || d < kept.d)) kept = Best{ true, d, GuideAct::Turnin, q.quest_id, entry, 0, at[1], at[2], at[3] };
                if (!best.ok || d < best.d) best = Best{ true, d, GuideAct::Turnin, q.quest_id, entry, 0, at[1], at[2], at[3] };
            }
            for (auto const& [qid, entry] : sObjectMgr->GetGOQuestInvolvedRelationReverseBounds(q.quest_id))
            {
                float d = 0.f; std::array<float, 7> at{};
                if (!nearest(GoSpawnsOf(entry), d, at)) continue;
                d -= 150.f;
                if (q.quest_id == commit.quest && (!kept.ok || d < kept.d)) kept = Best{ true, d, GuideAct::Turnin, q.quest_id, 0, entry, at[1], at[2], at[3] };
                if (!best.ok || d < best.d) best = Best{ true, d, GuideAct::Turnin, q.quest_id, 0, entry, at[1], at[2], at[3] };
            }
            continue;
        }
        if (q.level > p->GetLevel() + 3u) continue;   // red: later
        std::vector<uint32> go;
        std::vector<uint32> const mobs = WantedEntries(s, q.quest_id, &go);
        for (uint32 e : mobs)
        {
            float d = 0.f; std::array<float, 7> at{};
            if (!nearest(SpawnsOf(e), d, at)) continue;
            if (q.quest_id == commit.quest && (!kept.ok || d < kept.d)) kept = Best{ true, d, GuideAct::Work, q.quest_id, 0, 0, at[1], at[2], at[3] };
            if (!best.ok || d < best.d) best = Best{ true, d, GuideAct::Work, q.quest_id, 0, 0, at[1], at[2], at[3] };
        }
        for (uint32 e : go)
        {
            float d = 0.f; std::array<float, 7> at{};
            if (!nearest(GoSpawnsOf(e), d, at)) continue;
            if (q.quest_id == commit.quest && (!kept.ok || d < kept.d)) kept = Best{ true, d, GuideAct::Work, q.quest_id, 0, 0, at[1], at[2], at[3] };
            if (!best.ok || d < best.d) best = Best{ true, d, GuideAct::Work, q.quest_id, 0, 0, at[1], at[2], at[3] };
        }
    }
    }
    // Stick to the committed quest: another one wins only 150 y nearer, or when it is a turn-in and the commit isn't (finishing a quest
    // and handing it in on the way is what a player does). Ends the back and forth between two quests whose camps lie apart.
    if (kept.ok && best.ok && best.quest != kept.quest && !(best.act == GuideAct::Turnin && kept.act != GuideAct::Turnin)
        && best.d > kept.d - 150.f)
        best = kept;
    // A turn-in spot the navmesh can't reach (a cliff): skipped for 10 minutes, picked again next build. Only a far spot is checked
    // (beyond 40 y): a near npc the bot can see is walked in by the rule's last approach (its hut floor may not be meshed), and
    // skipping it sent Wet to the same npc's other spawn 360 y off and back.
    if (best.ok && best.act == GuideAct::Turnin && p->GetExactDist2d(best.x, best.y) > 40.f && !Reachable(p, best.x, best.y, best.z))
    {
        TC_LOG_INFO("playerbot.v2", "[guide_log] {} turn-in spot ({:.0f},{:.0f}) of quest {} has no path: skipped for 10 min", p->GetName(),
                    best.x, best.y, best.quest);
        std::lock_guard<std::mutex> lk(g_scan_mx);
        g_turnin_bad[guid].push_back(BadSpot{ best.x, best.y, now + 600 });
        g_log_pick.erase(guid);
        return;
    }
    std::lock_guard<std::mutex> lk(g_scan_mx);
    if (best.ok) g_log_commit[guid] = LogCommit{ best.quest, best.act == GuideAct::Turnin };
    LogPickCache& c = g_log_pick[guid];
    c.at_ms = c.used_ms = now_ms;
    c.sig = sig;
    c.best = best;
    }
    if (!best.ok) return;
    // The guide hands in this very quest: its spot (Polestar's, where players find the npc) over the raw spawn point.
    if (best.act == GuideAct::Turnin && out.act == GuideAct::Turnin && out.quest == best.quest && out.has_pos && out.map == map)
        return;
    {
        // The guide's goal clock waits while the quest log drives (its goal would time out and be skipped meanwhile).
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_prog.find(guid);
        if (it != g_prog.end() && it->second.goal_since) it->second.goal_since = now;
    }
    std::vector<uint32> offer = std::move(out.offer_ok);
    out.reset();
    out.offer_ok = std::move(offer);
    out.active = true;
    out.log_mode = true;
    out.act = best.act;
    out.quest = best.quest;
    out.npc = best.npc;
    out.object = best.object;
    out.gen = best.quest;   // one "goal" per quest for the rules' per-goal clocks
    out.step = 0xFFFF;
    out.focus.push_back(best.quest);
    if (best.act == GuideAct::Turnin) { out.has_pos = true; out.map = map; out.x = best.x; out.y = best.y; out.z = best.z; }
    static std::mutex log_mx;
    static std::unordered_map<uint64, uint32> last;
    std::lock_guard<std::mutex> lk2(log_mx);
    if (last[guid] != best.quest * 2u + (best.act == GuideAct::Turnin))
    {
        last[guid] = best.quest * 2u + (best.act == GuideAct::Turnin);
        TC_LOG_INFO("playerbot.v2", "[guide_log] {} quest log: {} quest {} ({:.0f} y)", p->GetName(),
                    best.act == GuideAct::Turnin ? "turn in" : "work on", best.quest, best.act == GuideAct::Turnin ? best.d + 150.f : best.d);
    }
}

void FindQuestMobs(Player const* p, BotSnapshot const& s, GuideView& out)
{
    if (!p || !out.active || out.act != GuideAct::Work || !out.quest) return;
    if (!p->IsAlive()) return;   // Scoon 2026-12-13: dead or a ghost: no quest mob search (State_Dead drives)
    std::vector<uint32> wanted_go;
    std::vector<uint32> const wanted = WantedEntries(s, out.quest, &wanted_go);
    bool open = false;   // anything of the goal's quest still to do with mobs, drops or objects
    for (auto const& q : s.quest_log.quests)
        if (q.quest_id == out.quest)
            for (auto const& o : q.objectives)
                if (!(o.amount > 0 && o.progress >= o.amount)
                    && (o.type == QUEST_OBJECTIVE_MONSTER || o.type == QUEST_OBJECTIVE_ITEM || o.type == QUEST_OBJECTIVE_GAMEOBJECT))
                    open = true;
    if (!open) return;
    out.qt_wanted = true;
    // Scoon 2026-12-13: no new pull on low HP / mana; the eat / drink rules run first.
    if (!p->IsInCombat()
        && (p->GetHealthPct() < 55.f || (p->GetPowerType() == POWER_MANA && p->GetMaxPower(POWER_MANA) > 0 && p->GetPowerPct(POWER_MANA) < 35.f)))
        out.rest_first = true;
    // Scoon 2026-12-13: just revived (50 % HP, the spirit healer's sickness): rest to 80 % HP / 60 % mana before the next pull, and keep
    // off the spot that killed it. A copy of the death mark, read once.
    uint32 const now_s = uint32(GameTime::GetGameTime());
    DeathMark death;
    {
        std::lock_guard<std::mutex> lk(g_death_mx);
        if (auto it = g_death.find(p->GetGUID().GetCounter()); it != g_death.end()) death = it->second;
    }
    if (!p->IsInCombat() && death.revived && now_s - death.revived <= kDeathRestSec
        && (p->GetHealthPct() < 70.f || (p->GetPowerType() == POWER_MANA && p->GetMaxPower(POWER_MANA) > 0 && p->GetPowerPct(POWER_MANA) < 50.f)))
    {
        if (!out.rest_first)
        {
            static std::mutex rest_log_mx;
            static std::unordered_map<uint64, uint32> rest_logged;   // guid -> death (game s) already logged
            std::lock_guard<std::mutex> lk(rest_log_mx);
            uint32& logged = rest_logged[p->GetGUID().GetCounter()];
            if (logged != death.died)
            {
                logged = death.died;
                TC_LOG_INFO("playerbot.v2", "[guide_death] {} rests after the revival: hp {:.0f}%, no new pull until 80 % (60 % mana)",
                            p->GetName(), p->GetHealthPct());
            }
        }
        out.rest_first = true;
    }
    bool avoid_logged = false;
    auto near_death = [&](float x, float y)
    {
        if (!NearDeathSpot(death, now_s, p->GetMapId(), x, y)) return false;
        if (!avoid_logged)
        {
            avoid_logged = true;
            static std::mutex av_log_mx;
            static std::unordered_map<uint64, uint32> av_last;   // guid -> game s of the last line (one per 30 s)
            std::lock_guard<std::mutex> lk(av_log_mx);
            uint32& t = av_last[p->GetGUID().GetCounter()];
            if (!t || now_s - t >= 30)
            {
                t = now_s;
                TC_LOG_INFO("playerbot.v2", "[guide_death] {} quest={}: quest mobs within {:.0f} y of the death spot ({:.0f},{:.0f}) taken "
                            "only when nothing else is in range ({} s left)", p->GetName(), out.quest, kDeathAvoidY, death.x, death.y,
                            kDeathAvoidSec - (now_s - death.revived));
            }
        }
        return true;
    };

    // Scoon 2026-12-13: the scans below run every ~2 s per bot, or at once when the goal quest or map changed, a cached target is no
    // longer one (dead, gone, out of range, someone else's fight, its objective done) or the cached spawn point was searched
    // (QuestSpawnSearched drops the cache). In between the last result is filled in again, at the target's current position.
    uint64 const guid = p->GetGUID().GetCounter();
    uint32 const now_ms = getMSTime();
    uint32 const map_id = p->GetMapId();
    auto creature_ok = [&](Creature const* c)
    {
        if (!c->IsAlive() || !c->IsInWorld() || c->IsInEvadeMode()) return false;
        if (c->GetLevel() > p->GetLevel() + 3u) return false;
        if (!p->IsValidAttackTarget(c)) return false;
        if (Unit const* v = c->GetVictim(); v && v != p) return false;   // someone else's fight
        return QuestWantsCreature(s, out.quest, c->GetEntry());
    };
    auto object_ok = [&](GameObject const* go)
    {
        if (!go->IsInWorld() || !go->isSpawned()) return false;
        if (!IsQuestTargetObject(s, go->GetEntry()) && !std::binary_search(wanted_go.begin(), wanted_go.end(), go->GetEntry())) return false;
        return go->ActivateToQuest(p);   // not lootable / usable for this character's quests right now
    };
    // Scoon 2026-12-13: the committed target first (see EngageState). Kept, with the watchdog, until done or blacklisted.
    {
        EngageState st;
        bool have = false;
        {
            std::lock_guard<std::mutex> lk(g_scan_mx);
            auto it = g_engage.find(guid);
            if (it != g_engage.end()) { st = it->second; have = true; }
            if (have && !st.target.IsEmpty() && EngageBlacklistedLocked(guid, st.target, now_ms)) st.target.Clear();
        }
        if (have && !st.target.IsEmpty() && st.quest == out.quest && st.map == map_id)
        {
            Creature const* cc = st.is_go ? nullptr : ObjectAccessor::GetCreature(*p, st.target);
            GameObject const* cg = st.is_go ? p->GetMap()->GetGameObject(st.target) : nullptr;
            WorldObject const* t = cc ? static_cast<WorldObject const*>(cc) : static_cast<WorldObject const*>(cg);
            bool const valid = t && p->GetExactDist2d(t) <= 200.f && (cc ? creature_ok(cc) : object_ok(cg));
            if (valid)
            {
                float const d = p->GetExactDist2d(t);
                // The clocks only run while the guide rule is steering at this target (walked to / attacked it in the last 3 s) and the
                // bot isn't busy (fighting, eating, resting, casting): herbing, a profession step, a vendor run or a meal is not a stall.
                uint32 steer = 0;
                {
                    std::lock_guard<std::mutex> lk(g_scan_mx);
                    if (auto it = g_engage_steer.find(guid); it != g_engage_steer.end()) steer = it->second;
                }
                bool const steering = steer && getMSTimeDiff(steer, now_ms) < 3000u;
                bool const busy = p->IsInCombat() || out.rest_first || p->IsNonMeleeSpellCast(false) || p->HasUnitState(UNIT_STATE_CASTING)
                               || p->IsSitState() || !steering;
                if (busy || d < st.best - 3.f) { st.best = std::min(st.best, d); st.progress_ms = now_ms; }
                char const* stall = nullptr;
                if (!busy && getMSTimeDiff(st.progress_ms, now_ms) > kEngageStallMs) stall = "no progress toward it for 15 s";
                float const reach = cc ? 8.f : 5.f;
                uint32 const pull_ms = cc ? (p->HasStealthAura() ? 20000u : kEngagePullMs) : 15000u;   // a stealthed opener lines up first
                if (!busy && d <= reach && !(cc && cc->IsInCombat()))
                {
                    if (!st.inrange_ms) st.inrange_ms = now_ms;
                    else if (getMSTimeDiff(st.inrange_ms, now_ms) > pull_ms)
                        stall = cc ? "in reach and it never came" : "at it 15 s and it was not used";
                }
                else if (busy) { if (st.inrange_ms) st.inrange_ms = now_ms; }   // held, not counted
                else st.inrange_ms = 0;
                if (stall)
                    EngageBlacklist(p, st.target, st.entry, now_ms, stall);   // falls through to a new pick below
                else
                {
                    if (cc)
                    {
                        out.qt_guid = st.target; out.qt_entry = st.entry;
                        out.qt_x = cc->GetPositionX(); out.qt_y = cc->GetPositionY(); out.qt_z = cc->GetPositionZ();
                    }
                    else
                    {
                        out.qo_guid = st.target; out.qo_entry = st.entry;
                        out.qo_x = cg->GetPositionX(); out.qo_y = cg->GetPositionY(); out.qo_z = cg->GetPositionZ();
                    }
                    std::lock_guard<std::mutex> lk(g_scan_mx);
                    g_engage[guid] = st;
                    return;
                }
            }
            std::lock_guard<std::mutex> lk(g_scan_mx);   // done (dead, looted, used) or blacklisted: the next pick is a fresh scan
            g_engage[guid].target.Clear();
            g_mob_scan.erase(guid);
        }
    }
    {
        MobScanCache c;
        bool have = false;
        {
            std::lock_guard<std::mutex> lk(g_scan_mx);
            auto it = g_mob_scan.find(guid);
            if (it != g_mob_scan.end()) { c = it->second; have = true; it->second.used_ms = now_ms; }
        }
        if (have && c.quest == out.quest && c.map == map_id && getMSTimeDiff(c.at_ms, now_ms) < kGuideScanMs)
        {
            bool ok = true;
            Creature const* cc = nullptr;
            GameObject const* cg = nullptr;
            if (!c.qt_guid.IsEmpty())
            {
                cc = ObjectAccessor::GetCreature(*p, c.qt_guid);
                ok = cc && cc->GetEntry() == c.qt_entry && p->GetExactDist2d(cc) <= 200.f && creature_ok(cc);
            }
            if (ok && !c.qo_guid.IsEmpty())
            {
                cg = p->GetMap()->GetGameObject(c.qo_guid);
                ok = cg && cg->GetEntry() == c.qo_entry && p->GetExactDist2d(cg) <= 200.f && object_ok(cg);
            }
            if (ok)
            {
                if (cc)
                {
                    out.qt_guid = c.qt_guid; out.qt_entry = c.qt_entry;
                    out.qt_x = cc->GetPositionX(); out.qt_y = cc->GetPositionY(); out.qt_z = cc->GetPositionZ();
                }
                if (cg)
                {
                    out.qo_guid = c.qo_guid; out.qo_entry = c.qo_entry;
                    out.qo_x = cg->GetPositionX(); out.qo_y = cg->GetPositionY(); out.qo_z = cg->GetPositionZ();
                }
                if (!cc && !cg && c.qs_set)
                {
                    out.qs_set = true; out.qs_x = c.qs_x; out.qs_y = c.qs_y; out.qs_z = c.qs_z; out.qs_entry = c.qs_entry;
                }
                return;
            }
        }
    }
    // Stores what the scans picked (also "nothing") for the next ~2 s.
    struct StoreOnExit
    {
        uint64 guid; uint32 now_ms, map; GuideView const& out;
        ~StoreOnExit()
        {
            std::lock_guard<std::mutex> lk(g_scan_mx);
            SweepScanCachesLocked(now_ms);
            MobScanCache& c = g_mob_scan[guid];
            c.at_ms = c.used_ms = now_ms;
            c.quest = out.quest; c.map = map;
            c.qt_guid = out.qt_guid; c.qt_entry = out.qt_entry;
            c.qo_guid = out.qo_guid; c.qo_entry = out.qo_entry;
            c.qs_set = out.qs_set; c.qs_x = out.qs_x; c.qs_y = out.qs_y; c.qs_z = out.qs_z; c.qs_entry = out.qs_entry;
        }
    } store_on_exit{ guid, now_ms, map_id, out };

    // 1. Live ones within 200 y, nearest first: a quest mob, and a usable quest object (box, herb, chest).
    {
        std::list<Creature*> found;
        Trinity::AllWorldObjectsInRange chk(p, 200.f);
        Trinity::CreatureListSearcher<Trinity::AllWorldObjectsInRange> searcher(p, found, chk);
        Cell::VisitAllObjects(p, searcher, 200.f);
        // Scoon 2026-12-13: pick the mob that pulls alone. Each idle hostile mob within 10 y of it costs 60 y of distance, and each
        // level above the bot 15 y; one with 3+ around it is taken only when nothing else is in range.
        // The pack count was O(n^2) over everything in 200 y (with IsHostileTo per pair). Now: the idle hostiles are listed once, the
        // quest candidates sorted by distance + level cost (a lower bound of their score), and packs counted only until that bound
        // can't beat the best so far. Same pick.
        struct Cand { Creature const* c; float base; };
        std::vector<Cand> cands;
        std::vector<Creature const*> idle_hostile;
        for (Creature const* c : found)
        {
            if (c->IsAlive() && !c->IsInCombat() && c->IsHostileTo(p) && !c->IsCritter()) idle_hostile.push_back(c);
            if (!creature_ok(c)) continue;
            cands.push_back({ c, p->GetExactDist2d(c) + (c->GetLevel() > p->GetLevel() ? 15.f * (c->GetLevel() - p->GetLevel()) : 0.f) });
        }
        {
            std::lock_guard<std::mutex> lk(g_scan_mx);   // Scoon 2026-12-13: blacklisted ones (unreachable, never came) are not candidates
            cands.erase(std::remove_if(cands.begin(), cands.end(), [&](Cand const& cd) { return EngageBlacklistedLocked(guid, cd.c->GetGUID(), now_ms); }),
                        cands.end());
        }
        for (Cand& cd : cands)
        {
            uint32 pack = 0;
            for (Creature const* o : idle_hostile)
                if (o != cd.c && o->GetExactDist2dSq(cd.c) <= 10.f * 10.f)
                    ++pack;
            cd.base += 60.f * pack;
            if (pack >= 3) cd.base += 1000.f;
            if (near_death(cd.c->GetPositionX(), cd.c->GetPositionY())) cd.base += 2000.f;   // Scoon 2026-12-13: what killed it: only when nothing else
        }
        std::stable_sort(cands.begin(), cands.end(), [](Cand const& a, Cand const& b) { return a.base < b.base; });
        // Scoon 2026-12-13: the best three by score are checked on the navmesh, in order; the first reachable one is the pick. An
        // unreachable one is blacklisted (so the next scans don't try it again).
        Creature const* best = nullptr;
        int checks = 0;
        for (Cand const& cd : cands)
        {
            if (checks >= 3) break;
            ++checks;
            if (Reachable(p, cd.c->GetPositionX(), cd.c->GetPositionY(), cd.c->GetPositionZ())) { best = cd.c; break; }
            EngageBlacklist(p, cd.c->GetGUID(), cd.c->GetEntry(), now_ms, "no path on the navmesh (cliff, ledge, walled in)");
        }
        if (best)
        {
            std::lock_guard<std::mutex> lk(g_scan_mx);
            EngageState& st = g_engage[guid];
            st = EngageState{};
            st.quest = out.quest; st.map = map_id; st.target = best->GetGUID(); st.is_go = false; st.entry = best->GetEntry();
            st.picked_ms = st.progress_ms = now_ms; st.best = p->GetExactDist2d(best);
        }
        if (best)
        {
            out.qt_guid = best->GetGUID();
            out.qt_entry = best->GetEntry();
            out.qt_x = best->GetPositionX(); out.qt_y = best->GetPositionY(); out.qt_z = best->GetPositionZ();
        }
    }
    {
        std::list<GameObject*> found;
        Trinity::AllWorldObjectsInRange chk(p, 200.f);
        Trinity::GameObjectListSearcher<Trinity::AllWorldObjectsInRange> searcher(p, found, chk);
        Cell::VisitAllObjects(p, searcher, 200.f);
        std::vector<std::pair<float, GameObject const*>> gos;
        for (GameObject const* go : found)
        {
            if (!object_ok(go)) continue;
            {
                std::lock_guard<std::mutex> lk(g_scan_mx);
                if (EngageBlacklistedLocked(guid, go->GetGUID(), now_ms)) continue;
            }
            gos.emplace_back(p->GetExactDist2dSq(go), go);
        }
        std::sort(gos.begin(), gos.end(), [](auto const& a, auto const& b) { return a.first < b.first; });
        GameObject const* best = nullptr;
        for (size_t k = 0; k < gos.size() && k < 2; ++k)
        {
            GameObject const* go = gos[k].second;
            if (Reachable(p, go->GetPositionX(), go->GetPositionY(), go->GetPositionZ())) { best = go; break; }
            EngageBlacklist(p, go->GetGUID(), go->GetEntry(), now_ms, "no path on the navmesh (cliff, ledge, walled in)");
        }
        // A quest mob is committed first (the rules fight before they loot); an object only when there's no mob.
        if (best && out.qt_guid.IsEmpty())
        {
            std::lock_guard<std::mutex> lk(g_scan_mx);
            EngageState& st = g_engage[guid];
            st = EngageState{};
            st.quest = out.quest; st.map = map_id; st.target = best->GetGUID(); st.is_go = true; st.entry = best->GetEntry();
            st.picked_ms = st.progress_ms = now_ms; st.best = p->GetExactDist2d(best);
        }
        if (best)
        {
            out.qo_guid = best->GetGUID();
            out.qo_entry = best->GetEntry();
            out.qo_x = best->GetPositionX(); out.qo_y = best->GetPositionY(); out.qo_z = best->GetPositionZ();
        }
    }
    if (!out.qt_guid.IsEmpty() || !out.qo_guid.IsEmpty()) return;

    // 2. The nearest spawn point of a wanted creature or object on this map not searched lately (where Questie would pin it).
    uint32 const now = uint32(GameTime::GetGameTime());
    // Scoon 2026-12-13: the nearest few unsearched spawn points, then checked on the navmesh in order: a spot the bot can't walk to
    // (other side of a cliff, inside rock) is marked searched at once instead of being walked at until the 45 s no-progress check.
    struct SpawnCand { float ds; float x, y, z; uint32 e; };
    std::vector<SpawnCand> sc;
    {
        std::lock_guard<std::mutex> lk(g_spawn_mx);
        auto consider = [&](std::vector<std::array<float, 7>> const& spawns, uint32 e)
        {
            for (auto const& sp : spawns)
            {
                if (uint32(sp[0]) != map_id || !SpawnPhaseOk(p, sp)) continue;
                if (Searched(guid, sp[1], sp[2], now)) continue;
                float const d = p->GetExactDist2dSq(sp[1], sp[2]);
                if (d > 1500.f * 1500.f) continue;   // the other end of the continent is not this goal's camp
                float ds = d;
                if (near_death(sp[1], sp[2])) ds += 3000.f * 3000.f;   // Scoon 2026-12-13: the death spot's camp after every other one
                sc.push_back({ ds, sp[1], sp[2], sp[3], e });
            }
        };
        for (uint32 e : wanted) consider(SpawnsOf(e), e);
        for (uint32 e : wanted_go) consider(GoSpawnsOf(e), e);
    }
    std::sort(sc.begin(), sc.end(), [](SpawnCand const& a, SpawnCand const& b) { return a.ds < b.ds; });
    int checks = 0;
    for (SpawnCand const& cd : sc)
    {
        if (checks >= 3) break;
        bool dup = false;   // a spot within 30 y of one already rejected this scan: same ledge
        for (SpawnCand const* q = sc.data(); q != &cd; ++q)
            if ((q->x - cd.x) * (q->x - cd.x) + (q->y - cd.y) * (q->y - cd.y) < 30.f * 30.f) { dup = true; break; }
        if (dup) continue;
        ++checks;
        if (Reachable(p, cd.x, cd.y, cd.z))
        {
            out.qs_set = true; out.qs_x = cd.x; out.qs_y = cd.y; out.qs_z = cd.z; out.qs_entry = cd.e;
            return;
        }
        TC_LOG_INFO("playerbot.v2", "[guide_engage] {} spawn point ({:.0f},{:.0f}) of {} has no path: marked searched", p->GetName(), cd.x, cd.y, cd.e);
        std::lock_guard<std::mutex> lk(g_spawn_mx);
        g_searched[guid].push_back({ std::array<float, 2>{ cd.x, cd.y }, now + 180 });
    }
}

// Scoon 2026-12-13: guide cost per snapshot (BuildView, LogPick, FindQuestMobs), logged at most once a minute per bot with the
// worst of the minute.
void NotePerf(Player const* p, uint32 view_us, uint32 log_us, uint32 mobs_us)
{
    if (!p) return;
    uint64 const guid = p->GetGUID().GetCounter();
    uint32 const now_ms = getMSTime();
    uint32 n = 0, mv = 0, ml = 0, mm = 0;
    {
        std::lock_guard<std::mutex> lk(g_scan_mx);
        PerfNote& pn = g_perf_note[guid];
        if (!pn.at_ms) pn.at_ms = now_ms;
        pn.used_ms = now_ms;
        ++pn.n;
        pn.max_view = std::max(pn.max_view, view_us);
        pn.max_log = std::max(pn.max_log, log_us);
        pn.max_mobs = std::max(pn.max_mobs, mobs_us);
        if (getMSTimeDiff(pn.at_ms, now_ms) < 60 * IN_MILLISECONDS) return;
        n = pn.n; mv = pn.max_view; ml = pn.max_log; mm = pn.max_mobs;
        pn = PerfNote{};
        pn.at_ms = pn.used_ms = now_ms;
    }
    TC_LOG_INFO("playerbot.v2", "[guide_perf] {} view {}us log {}us mobs {}us (worst of {} builds in the last minute: view {}us log {}us mobs {}us)",
                p->GetName(), view_us, log_us, mobs_us, n, mv, ml, mm);
}

// Scoon 2026-12-13: walks that go around mob camps ([guide_path]). The bot pulled extra mobs walking to its target, a spawn point,
// a vendor or a turn-in: the straight walk went through camps. NoteWalk (bot worker) hands over where the guide walks;
// PlanWalkDetour (snapshot build, world thread: the grid and the navmesh are read here, as FindQuestMobs does) checks the path.
namespace {

struct WalkNote { uint32 map = 0; float x = 0.f, y = 0.f, z = 0.f; bool fresh = false; };
struct DetState
{
    float dx = 0.f, dy = 0.f;                // the walk's spot this state is for
    uint32 seen_ms = 0;                      // last build that saw a fresh NoteWalk (the walk still goes on)
    uint32 eval_ms = 0;                      // last path check
    bool has_det = false;
    float wx = 0.f, wy = 0.f, wz = 0.f;      // the detour waypoint
    uint32 det_since = 0;
    uint8 det_count = 0;                     // detours taken on the way to this spot (at most kMaxDetours)
    uint32 hazards = 0;                      // last check: mobs on the path (logged when it changes)
};
std::mutex g_walk_mx;
std::unordered_map<uint64, WalkNote> g_walk_note;   // under g_walk_mx
std::unordered_map<uint64, DetState> g_det;          // under g_walk_mx (world thread / build workers)

constexpr float  kDetScanLen     = 120.f;   // path length checked from the bot (further on is checked when it gets nearer)
constexpr float  kDetGridRadius  = 160.f;   // creatures looked at (covers the waypoint's path on too)
constexpr float  kDetMargin      = 3.f;     // on top of the aggro reach: snapshot latency, a mob wandering a step
constexpr uint32 kDetEvalMs      = 3000u;   // a walk's path is re-checked at most this often
constexpr uint32 kDetTimeoutMs   = 25000u;  // a detour not reached in this time is dropped
constexpr int    kDetMaxPaths    = 7;       // PathGenerator calls per check, the walk's own path included
constexpr uint8  kMaxDetours     = 3;

struct Hazard { float x, y, z, r; uint32 entry; };

// An idle creature that would start a fight on `p` walking by: alive, hostile, aggressive, no victim, out of combat.
bool WouldAggro(Player const* p, Creature const* c)
{
    if (!c->IsAlive() || !c->IsInWorld() || c->IsInCombat() || c->IsInEvadeMode() || c->GetVictim()) return false;
    if (c->IsCritter() || c->IsCivilian() || c->IsImmuneToPC() || !c->HasReactState(REACT_AGGRESSIVE)) return false;
    if (c->HasUnitFlag(UnitFlags(UNIT_FLAG_NON_ATTACKABLE | UNIT_FLAG_UNINTERACTIBLE))) return false;
    if (!c->IsHostileTo(p)) return false;
    return true;
}

float SegDist3d(float px, float py, float pz, G3D::Vector3 const& a, G3D::Vector3 const& b)
{
    float const vx = b.x - a.x, vy = b.y - a.y, vz = b.z - a.z;
    float const l2 = vx * vx + vy * vy + vz * vz;
    float t = l2 > 0.0001f ? ((px - a.x) * vx + (py - a.y) * vy + (pz - a.z) * vz) / l2 : 0.f;
    t = std::clamp(t, 0.f, 1.f);
    float const cx = a.x + vx * t - px, cy = a.y + vy * t - py, cz = a.z + vz * t - pz;
    return std::sqrt(cx * cx + cy * cy + cz * cz);
}

// Mobs whose reach the first `max_len` yards of the path cross. first_* = where the first one is met (index in `hz`, the segment's
// direction there). Returns the count; `hit` marks them.
uint32 PathDanger(Movement::PointsArray const& pts, std::vector<Hazard> const& hz, float max_len, std::vector<uint8>& hit,
                  int& first, float& dir_x, float& dir_y)
{
    hit.assign(hz.size(), 0);
    first = -1;
    uint32 n = 0;
    float walked = 0.f;
    for (size_t k = 1; k < pts.size() && walked < max_len; ++k)
    {
        G3D::Vector3 const& a = pts[k - 1];
        G3D::Vector3 const& b = pts[k];
        float const len = std::sqrt((b.x - a.x) * (b.x - a.x) + (b.y - a.y) * (b.y - a.y));
        for (size_t h = 0; h < hz.size(); ++h)
        {
            if (hit[h]) continue;
            if (SegDist3d(hz[h].x, hz[h].y, hz[h].z, a, b) > hz[h].r) continue;
            hit[h] = 1; ++n;
            if (first < 0 && len > 0.01f) { first = int(h); dir_x = (b.x - a.x) / len; dir_y = (b.y - a.y) / len; }
        }
        walked += len;
    }
    return n;
}

float PathLen(Movement::PointsArray const& pts)
{
    float l = 0.f;
    for (size_t k = 1; k < pts.size(); ++k)
        l += std::sqrt((pts[k].x - pts[k - 1].x) * (pts[k].x - pts[k - 1].x) + (pts[k].y - pts[k - 1].y) * (pts[k].y - pts[k - 1].y));
    return l;
}

// A path that gets where it was asked to go (navmesh all the way, its end at the spot).
bool PathOk(PathGenerator const& path, float x, float y)
{
    if (path.GetPathType() & (PATHFIND_NOPATH | PATHFIND_INCOMPLETE | PATHFIND_SHORTCUT | PATHFIND_NOT_USING_PATH)) return false;
    auto const& pts = path.GetPath();
    if (pts.size() < 2) return false;
    G3D::Vector3 const& e = pts.back();
    return (e.x - x) * (e.x - x) + (e.y - y) * (e.y - y) < 4.f * 4.f;
}

} // namespace

void NoteWalk(uint64 guid, uint32 map, float x, float y, float z)
{
    std::lock_guard<std::mutex> lk(g_walk_mx);
    WalkNote& w = g_walk_note[guid];
    w.map = map; w.x = x; w.y = y; w.z = z; w.fresh = true;
}

void PlanWalkDetour(Player const* p, GuideView& out)
{
    if (!p || !out.active) return;
    uint64 const guid = p->GetGUID().GetCounter();
    uint32 const now = GameTime::GetGameTimeMS();
    WalkNote w;
    DetState st;
    {
        std::lock_guard<std::mutex> lk(g_walk_mx);
        auto it = g_walk_note.find(guid);
        if (it == g_walk_note.end()) return;
        w = it->second;
        it->second.fresh = false;
        st = g_det[guid];
    }
    auto publish = [&]()
    {
        if (st.has_det) { out.det_set = true; out.det_for_x = st.dx; out.det_for_y = st.dy; out.det_x = st.wx; out.det_y = st.wy; out.det_z = st.wz; }
        std::lock_guard<std::mutex> lk(g_walk_mx);
        g_det[guid] = st;
    };
    float const bx = p->GetPositionX(), by = p->GetPositionY(), bz = p->GetPositionZ();
    // A new spot (8 y off the last): start over.
    if ((st.dx - w.x) * (st.dx - w.x) + (st.dy - w.y) * (st.dy - w.y) > 8.f * 8.f)
        st = DetState{ w.x, w.y };
    if (w.fresh) st.seen_ms = now | 1u;
    // No walk for 2 s, a fight, dead, another map, in a vehicle / on a taxi: no detour.
    if (!st.seen_ms || now - st.seen_ms > 2000u || p->IsInCombat() || !p->IsAlive() || w.map != p->GetMapId() || p->IsInFlight()
        || p->GetVehicle() || p->GetMap()->IsDungeon())
    {
        st.has_det = false;
        publish();
        return;
    }
    if (st.has_det)
    {
        float const dd = std::sqrt((st.wx - bx) * (st.wx - bx) + (st.wy - by) * (st.wy - by));
        if (dd < 5.f)
        {
            TC_LOG_INFO("playerbot.v2", "[guide_path] {} detour point ({:.0f},{:.0f}) reached, on to ({:.0f},{:.0f})", p->GetName(), st.wx, st.wy, w.x, w.y);
            st.has_det = false; st.eval_ms = 0;   // check the rest of the way from here
        }
        else if (now - st.det_since > kDetTimeoutMs)
        {
            TC_LOG_INFO("playerbot.v2", "[guide_path] {} detour point ({:.0f},{:.0f}) not reached in {} s: dropped, walking straight", p->GetName(), st.wx, st.wy, kDetTimeoutMs / 1000u);
            st.has_det = false; st.det_count = kMaxDetours; st.eval_ms = now | 1u;
        }
        else { publish(); return; }
    }
    float const d = std::sqrt((w.x - bx) * (w.x - bx) + (w.y - by) * (w.y - by));
    if (d < 25.f || d > 600.f || st.det_count >= kMaxDetours || (st.eval_ms && now - st.eval_ms < kDetEvalMs)) { publish(); return; }
    st.eval_ms = now | 1u;

    // The idle hostile mobs around, less the ones at the walk's own spot (it can't be reached without them: FindQuestMobs' job).
    std::vector<Hazard> hz;
    {
        std::list<Creature*> found;
        Trinity::AllWorldObjectsInRange chk(p, kDetGridRadius);
        Trinity::CreatureListSearcher<Trinity::AllWorldObjectsInRange> searcher(p, found, chk);
        Cell::VisitAllObjects(p, searcher, kDetGridRadius);
        for (Creature const* c : found)
        {
            if (!WouldAggro(p, c)) continue;
            // Creature::CanStartAttack: IsWithinDistInMap(who, GetAttackDistance(who)) - both combat reaches on top.
            float const r = c->GetAttackDistance(p) + c->GetCombatReach() + p->GetCombatReach() + kDetMargin;
            float const tx = c->GetPositionX() - w.x, ty = c->GetPositionY() - w.y, tz = c->GetPositionZ() - w.z;
            if (tx * tx + ty * ty + tz * tz <= (r + 5.f) * (r + 5.f)) continue;
            hz.push_back(Hazard{ c->GetPositionX(), c->GetPositionY(), c->GetPositionZ(), r, c->GetEntry() });
        }
    }
    if (hz.empty()) { if (st.hazards) st.hazards = 0; publish(); return; }

    int paths = 0;
    std::vector<uint8> hit;
    int first = -1;
    float dir_x = 0.f, dir_y = 0.f;
    float base_len = 0.f;
    uint32 base_n = 0;
    {
        PathGenerator path(p);
        ++paths;
        if (!BotMovement::SehSafeCalculatePath(path, w.x, w.y, w.z) || (path.GetPathType() & (PATHFIND_NOPATH | PATHFIND_NOT_USING_PATH)))
        { publish(); return; }   // the walker's own path_fail handling deals with it
        base_n = PathDanger(path.GetPath(), hz, kDetScanLen, hit, first, dir_x, dir_y);
        base_len = PathLen(path.GetPath());
    }
    if (!base_n || first < 0)
    {
        if (st.hazards) TC_LOG_INFO("playerbot.v2", "[guide_path] {} path to ({:.0f},{:.0f}) clear now", p->GetName(), w.x, w.y);
        st.hazards = 0;
        publish();
        return;
    }
    // The camp: the first mob met and the others on the path within 25 y of it.
    Hazard const& f = hz[size_t(first)];
    float cx = 0.f, cy = 0.f, cz = 0.f, cr = 0.f;
    uint32 cn = 0;
    for (size_t h = 0; h < hz.size(); ++h)
        if (hit[h] && (hz[h].x - f.x) * (hz[h].x - f.x) + (hz[h].y - f.y) * (hz[h].y - f.y) <= 25.f * 25.f)
        { cx += hz[h].x; cy += hz[h].y; cz += hz[h].z; ++cn; }
    cx /= float(cn); cy /= float(cn); cz /= float(cn);
    for (size_t h = 0; h < hz.size(); ++h)
        if (hit[h] && (hz[h].x - f.x) * (hz[h].x - f.x) + (hz[h].y - f.y) * (hz[h].y - f.y) <= 25.f * 25.f)
            cr = std::max(cr, std::sqrt((hz[h].x - cx) * (hz[h].x - cx) + (hz[h].y - cy) * (hz[h].y - cy)) + hz[h].r);

    // Side waypoints: left / right of the camp, square to the path where it meets the camp; the near side first.
    float const px = -dir_y, py = dir_x;
    float const off1 = std::clamp(cr + 6.f, 20.f, 45.f), off2 = std::clamp(cr + 16.f, 20.f, 45.f);
    float const near_sign = ((bx - cx) * px + (by - cy) * py) >= 0.f ? 1.f : -1.f;
    float const offs[4] = { off1 * near_sign, -off1 * near_sign, off2 * near_sign, -off2 * near_sign };
    Map* m = p->GetMap();
    int checked = 0;
    bool found_det = false;
    std::vector<uint8> hit2;
    for (int i = 0; i < 4 && paths < kDetMaxPaths && !found_det; ++i)
    {
        if (i >= 2 && off2 - off1 < 4.f) break;
        float const wx = cx + px * offs[i], wy = cy + py * offs[i];
        float const wz = m->GetHeight(p->GetPhaseShift(), wx, wy, std::max(cz, bz) + 10.f, true, 40.f);
        if (wz <= INVALID_HEIGHT + 1.f) continue;
        ++checked;
        int f2 = -1; float d2x = 0.f, d2y = 0.f;
        PathGenerator to_wp(p);
        ++paths;
        if (!BotMovement::SehSafeCalculatePath(to_wp, wx, wy, wz) || !PathOk(to_wp, wx, wy)) continue;
        float const l1 = PathLen(to_wp.GetPath());
        if (PathDanger(to_wp.GetPath(), hz, 1e9f, hit2, f2, d2x, d2y)) continue;
        if (paths >= kDetMaxPaths) break;
        PathGenerator on(p);
        ++paths;
        if (!BotMovement::SehSafeCalculatePathFrom(on, wx, wy, wz, w.x, w.y, w.z)
            || (on.GetPathType() & (PATHFIND_NOPATH | PATHFIND_NOT_USING_PATH)))
            continue;
        float const l2 = PathLen(on.GetPath());
        if (base_len > 0.f && l1 + l2 > base_len * 1.8f + 40.f) continue;   // a long way round: not worth it
        if (PathDanger(on.GetPath(), hz, std::max(0.f, kDetScanLen - l1), hit2, f2, d2x, d2y)) continue;
        st.has_det = true; st.wx = wx; st.wy = wy; st.wz = wz; st.det_since = now | 1u; ++st.det_count;
        found_det = true;
        TC_LOG_INFO("playerbot.v2", "[guide_path] {} path to ({:.0f},{:.0f}) {:.0f} y crosses {} idle mob(s) (camp of {} at ({:.0f},{:.0f}) entry={}): detour via ({:.0f},{:.0f}), {:.0f} y instead of {:.0f} y, {} path(s)",
                    p->GetName(), w.x, w.y, d, base_n, cn, cx, cy, f.entry, wx, wy, l1 + l2, base_len, paths);
    }
    if (!found_det && st.hazards != base_n)
        TC_LOG_INFO("playerbot.v2", "[guide_path] {} path to ({:.0f},{:.0f}) {:.0f} y crosses {} idle mob(s) (camp of {} at ({:.0f},{:.0f}) entry={}): no clean detour ({} point(s), {} path(s)), walking straight",
                    p->GetName(), w.x, w.y, d, base_n, cn, cx, cy, f.entry, checked, paths);
    st.hazards = base_n;
    publish();
}

bool IsQuestTargetObject(BotSnapshot const& s, uint32 go_entry)
{
    if (!go_entry) return false;
    for (auto const& q : s.quest_log.quests)
    {
        if (q.state == 1 || q.unachievable) continue;
        for (auto const& o : q.objectives)
        {
            if (o.amount > 0 && o.progress >= o.amount) continue;
            if (o.type == QUEST_OBJECTIVE_GAMEOBJECT && uint32(o.object_id) == go_entry) return true;
            if (o.type == QUEST_OBJECTIVE_ITEM && o.object_id > 0)
            {
                uint32 const item = uint32(o.object_id);
                if (QuestItemDropsFromGameObject(item, go_entry)) return true;
                if (std::vector<uint32> const* drops = sObjectMgr->GetGameObjectQuestItemList(go_entry))
                    if (std::find(drops->begin(), drops->end(), item) != drops->end()) return true;
            }
        }
    }
    return false;
}

bool IsEnabled(uint64 guid)
{
    std::lock_guard<std::mutex> lk(g_mx);
    auto it = g_prog.find(guid);
    return it != g_prog.end() && it->second.enabled;
}


// ---- Scoon 2026-12-02: riding and a mount at 40 (an errand ahead of the guide's goal; the guide waits) ----
namespace
{
constexpr uint32 kSkillRiding = 762;
struct NpcSpot { uint32 entry = 0; uint32 map = 0; float x = 0, y = 0, z = 0; uint32 faction = 0; };
std::vector<NpcSpot> g_riding_trainers, g_mount_vendors;
bool g_errand_built = false;
std::unordered_map<uint64, uint32> g_errand_cooldown;   // guid -> game seconds (under g_mx)

bool StepsRiding(SpellInfo const* si)
{
    if (!si) return false;
    for (SpellEffectInfo const& e : si->GetEffects())
        if ((e.Effect == SPELL_EFFECT_SKILL_STEP || e.Effect == SPELL_EFFECT_SKILL) && uint32(e.MiscValue) == kSkillRiding) return true;
    return false;
}

bool TeachesRiding(uint32 spell_id)
{
    SpellInfo const* si = sSpellMgr->GetSpellInfo(spell_id, DIFFICULTY_NONE);
    if (StepsRiding(si)) return true;
    if (si)
        for (SpellEffectInfo const& e : si->GetEffects())
            if (e.Effect == SPELL_EFFECT_LEARN_SPELL && StepsRiding(sSpellMgr->GetSpellInfo(e.TriggerSpell, DIFFICULTY_NONE))) return true;
    return false;
}

bool IsMountItem(ItemTemplate const* t)
{
    return t && t->GetClass() == ITEM_CLASS_MISCELLANEOUS && t->GetSubClass() == ITEM_SUBCLASS_MISCELLANEOUS_MOUNT;
}

void BuildErrandSpots()
{
    if (g_errand_built) return;
    g_errand_built = true;
    std::unordered_map<uint32, uint8> kind;   // entry -> 1 riding trainer, 2 mount vendor, 0 neither
    for (auto const& [spawn_id, data] : sObjectMgr->GetAllCreatureData())
    {
        uint32 const entry = data.id;
        auto it = kind.find(entry);
        if (it == kind.end())
        {
            uint8 k = 0;
            if (Trainer::Trainer const* tr = sObjectMgr->GetTrainer(sObjectMgr->GetCreatureDefaultTrainer(entry)))
                for (Trainer::Spell const& ts : tr->GetSpells())
                    if (TeachesRiding(ts.SpellId)) { k = 1; break; }
            if (!k)
                if (VendorItemData const* items = sObjectMgr->GetNpcVendorItemList(entry))
                    for (VendorItem const& vi : items->m_items)
                        if (IsMountItem(sObjectMgr->GetItemTemplate(vi.item))) { k = 2; break; }
            it = kind.emplace(entry, k).first;
        }
        if (!it->second) continue;
        CreatureTemplate const* ct = sObjectMgr->GetCreatureTemplate(entry);
        NpcSpot sp;
        sp.entry = entry; sp.map = data.mapId;
        sp.x = data.spawnPoint.GetPositionX(); sp.y = data.spawnPoint.GetPositionY(); sp.z = data.spawnPoint.GetPositionZ();
        sp.faction = ct ? ct->faction : 0u;
        (it->second == 1 ? g_riding_trainers : g_mount_vendors).push_back(sp);
    }
    TC_LOG_INFO("playerbot.v2", "[guide] errands: {} riding trainer spawns, {} mount vendor spawns", g_riding_trainers.size(),
                g_mount_vendors.size());
}

bool FriendlyTo(Player const* p, uint32 faction)
{
    FactionTemplateEntry const* mine = p->GetFactionTemplateEntry();
    FactionTemplateEntry const* theirs = sFactionTemplateStore.LookupEntry(faction);
    return mine && theirs && !mine->IsHostileTo(theirs);
}

bool KnowsMount(Player const* p)
{
    for (auto const& [spell_id, ps] : p->GetSpellMap())
    {
        if (ps.state == PLAYERSPELL_REMOVED || ps.disabled) continue;
        if (SpellInfo const* si = sSpellMgr->GetSpellInfo(spell_id, DIFFICULTY_NONE))
            if (si->HasAura(SPELL_AURA_MOUNTED)) return true;
    }
    return false;
}

// The errand now: riding at the nearest friendly trainer, then the cheapest mount the character can use at the nearest vendor.
// False when none, not affordable yet or cooling down (looked at again every 60 s).
bool PickErrand(Player const* p, GuideView& out)
{
    if (p->GetLevel() < 40 || p->IsInFlight() || p->GetMap()->Instanceable()) return false;
    uint32 const now = uint32(GameTime::GetGameTime());
    uint64 const guid = p->GetGUID().GetCounter();
    auto cd = g_errand_cooldown.find(guid);
    if (cd != g_errand_cooldown.end() && now < cd->second) return false;
    bool const riding = p->HasSkill(kSkillRiding);
    if (riding && KnowsMount(p)) { g_errand_cooldown[guid] = now + 60; return false; }
    BuildErrandSpots();
    NpcSpot const* best = nullptr;
    uint32 best_item = 0;
    float bd = 0.f;
    for (NpcSpot const& sp : riding ? g_mount_vendors : g_riding_trainers)
    {
        if (sp.map != p->GetMapId() || !FriendlyTo(p, sp.faction)) continue;
        uint32 item = 0;
        if (!riding)
        {
            bool ok = false;
            if (Trainer::Trainer const* tr = sObjectMgr->GetTrainer(sObjectMgr->GetCreatureDefaultTrainer(sp.entry)))
                for (Trainer::Spell const& ts : tr->GetSpells())
                    if (TeachesRiding(ts.SpellId) && ts.ReqLevel <= p->GetLevel() && ts.MoneyCost <= p->GetMoney()) { ok = true; break; }
            if (!ok) continue;
        }
        else
        {
            VendorItemData const* items = sObjectMgr->GetNpcVendorItemList(sp.entry);
            if (!items) continue;
            uint64 cheapest = ~uint64(0);
            for (VendorItem const& vi : items->m_items)
            {
                ItemTemplate const* t = sObjectMgr->GetItemTemplate(vi.item);
                if (!IsMountItem(t) || vi.ExtendedCost) continue;
                if (!t->GetAllowableRace().HasRace(p->GetRace())) continue;
                if (t->GetRequiredReputationFaction() &&
                    uint32(p->GetReputationRank(t->GetRequiredReputationFaction())) < t->GetRequiredReputationRank()) continue;
                if (t->GetBaseRequiredLevel() > int32(p->GetLevel()) || t->GetBuyPrice() > p->GetMoney()) continue;
                if (t->GetBuyPrice() < cheapest) { cheapest = t->GetBuyPrice(); item = vi.item; }
            }
            if (!item) continue;
        }
        float const d = p->GetExactDist2dSq(sp.x, sp.y);
        if (!best || d < bd) { best = &sp; bd = d; best_item = item; }
    }
    if (!best) { g_errand_cooldown[guid] = now + 60; return false; }
    out.active = true;
    out.allow_native = false;
    out.errand = true;
    out.act = riding ? GuideAct::Buy : GuideAct::Train;
    out.npc = best->entry;
    out.item = best_item;
    out.count = riding ? 1 : 0;
    out.has_pos = true; out.map = best->map; out.x = best->x; out.y = best->y; out.z = best->z;
    return true;
}
} // namespace

void ErrandFailed(uint64 guid) { ErrandWait(guid, 1800); }

// ---- Scoon 2026-12-13: vendor runs ----
namespace
{
struct VendorSpot { uint32 entry = 0; uint32 map = 0; float x = 0, y = 0, z = 0; uint32 faction = 0; bool repair = false;
                   uint8 phase_flags = 0; uint16 phase_id = 0; uint32 phase_group = 0; };
std::vector<VendorSpot> g_vendor_spots;
bool g_vendor_built = false;
std::mutex g_vendor_mx;
std::unordered_map<uint64, uint32> g_vendor_cd;                                         // guid -> no vendor run until (game s)
std::unordered_map<uint64, std::vector<std::pair<std::array<float, 2>, uint32>>> g_vendor_bad;   // guid -> vendor spot, until

void BuildVendorSpots()
{
    if (g_vendor_built) return;
    g_vendor_built = true;
    for (auto const& [spawn_id, data] : sObjectMgr->GetAllCreatureData())
    {
        CreatureTemplate const* ct = sObjectMgr->GetCreatureTemplate(data.id);
        if (!ct || !(ct->npcflag & UNIT_NPC_FLAG_VENDOR)) continue;
        VendorItemData const* items = sObjectMgr->GetNpcVendorItemList(data.id);
        if (!items || items->m_items.empty()) continue;
        VendorSpot v;
        v.entry = data.id; v.map = data.mapId; v.faction = ct->faction; v.repair = (ct->npcflag & UNIT_NPC_FLAG_REPAIR) != 0;
        v.x = data.spawnPoint.GetPositionX(); v.y = data.spawnPoint.GetPositionY(); v.z = data.spawnPoint.GetPositionZ();
        v.phase_flags = data.phaseUseFlags; v.phase_id = uint16(data.phaseId); v.phase_group = data.phaseGroup;
        g_vendor_spots.push_back(v);
    }
    TC_LOG_INFO("playerbot.v2", "[guide] vendor runs: {} vendor spawns", g_vendor_spots.size());
}

uint32 LowestDurabilityPct(Player const* p)
{
    uint32 low = 100;
    for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
        if (Item const* it = p->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
        {
            uint32 const maxd = *it->m_itemData->MaxDurability;
            if (!maxd) continue;
            uint32 const pct = *it->m_itemData->Durability * 100 / maxd;
            low = std::min(low, pct);
        }
    return low;
}

bool HasGreysToSell(Player const* p)
{
    bool found = false;
    p->ForEachItem(ItemSearchLocation::Inventory, [&](Item* it)
    {
        ItemTemplate const* t = it->GetTemplate();
        if (t && t->GetQuality() == ITEM_QUALITY_POOR && t->GetSellPrice() > 0) { found = true; return ItemSearchCallbackResult::Stop; }
        return ItemSearchCallbackResult::Continue;
    });
    return found;
}

bool PickVendorErrand(Player const* p, GuideView& out)
{
    if (p->IsInFlight() || p->GetMap()->Instanceable()) return false;
    uint64 const guid = p->GetGUID().GetCounter();
    uint32 const now = uint32(GameTime::GetGameTime());
    bool const broken = LowestDurabilityPct(p) <= 20;
    bool const full = p->GetFreeInventorySlotCount() <= 2 && HasGreysToSell(p);
    if (!broken && !full) return false;
    std::lock_guard<std::mutex> lk(g_vendor_mx);
    auto cd = g_vendor_cd.find(guid);
    if (cd != g_vendor_cd.end() && now < cd->second) return false;
    BuildVendorSpots();
    auto& bad = g_vendor_bad[guid];
    bad.erase(std::remove_if(bad.begin(), bad.end(), [&](auto const& e) { return e.second <= now; }), bad.end());
    VendorSpot const* best = nullptr;
    float bd = 0.f;
    for (VendorSpot const& v : g_vendor_spots)
    {
        if (v.map != p->GetMapId() || (broken && !v.repair) || !FriendlyTo(p, v.faction)) continue;
        if ((v.phase_flags || v.phase_id || v.phase_group) && !PhasingHandler::InDbPhaseShift(p, v.phase_flags, v.phase_id, v.phase_group)) continue;
        bool skip = false;
        for (auto const& b : bad)
            if (std::fabs(b.first[0] - v.x) < 5.f && std::fabs(b.first[1] - v.y) < 5.f) { skip = true; break; }
        if (skip) continue;
        float const d = p->GetExactDist2dSq(v.x, v.y);
        if (!best || d < bd) { best = &v; bd = d; }
    }
    if (!best) return false;
    out.active = true;
    out.allow_native = false;
    out.errand = true;
    out.vendor_errand = true;
    out.act = GuideAct::Buy;
    out.npc = best->entry;
    out.item = 0;
    out.count = 0;
    out.has_pos = true; out.map = best->map; out.x = best->x; out.y = best->y; out.z = best->z;
    return true;
}
} // namespace

void VendorErrandDone(uint64 guid)
{
    std::lock_guard<std::mutex> lk(g_vendor_mx);
    g_vendor_cd[guid] = uint32(GameTime::GetGameTime()) + 600;
}

void VendorErrandFailed(uint64 guid, float x, float y)
{
    std::lock_guard<std::mutex> lk(g_vendor_mx);
    g_vendor_bad[guid].push_back({ std::array<float, 2>{ x, y }, uint32(GameTime::GetGameTime()) + 1800 });
}

// ---- Scoon 2026-12-06: headless self-play ----

bool IsHeadlessSelf(uint64 guid)
{
    std::lock_guard<std::mutex> lk(g_hs_mx);
    return g_headless_self.count(guid) != 0;
}

bool SelfDriven(Player const* p)
{
    if (!p || !p->GetSession()) return false;
    if (!p->GetSession()->IsBot()) return true;
    return IsHeadlessSelf(p->GetGUID().GetCounter());
}

std::string SelfPlayStart(std::string const& name)
{
    ObjectGuid const g = sCharacterCache->GetCharacterGuidByName(name);
    if (g.IsEmpty()) return "selfplay: no character named " + name + ".";
    uint64 const guid = g.GetCounter();
    if (Player* p = ObjectAccessor::FindConnectedPlayer(g))
        if (p->GetSession() && !p->GetSession()->IsBot())
            return "selfplay: " + name + " is logged in by its player; use `.playerbot self go` in game.";
    {
        std::lock_guard<std::mutex> lk(g_hs_mx);
        g_headless_self.insert(guid);
        g_headless_pending.insert(guid);
    }
    if (!Playerbot::Services::Lifecycle().is_bot(guid))
        Playerbot::Services::Lifecycle().mark_as_bot_transient(guid);
    Playerbot::Services::Owners().SetOwner(guid, sCharacterCache->GetCharacterAccountIdByGuid(g), /*player_guid=*/0u);
    if (ObjectAccessor::FindConnectedPlayer(g))
        return "selfplay: " + name + " is online headless; self-play starts on its next tick.";
    auto res = Playerbot::Services::SessionMgr().LoginBot(g);
    if (!res.ok)
    {
        std::lock_guard<std::mutex> lk(g_hs_mx);
        g_headless_self.erase(guid);
        g_headless_pending.erase(guid);
        return "selfplay: login refused for " + name + ": " + res.reason;
    }
    TC_LOG_INFO("playerbot.v2", "[selfplay] {} logging in headless for self-play", name);
    return "selfplay: " + name + " logging in headless; self-play (Polestar guide) starts when it is in the world.";
}

std::string SelfPlayStop(std::string const& name)
{
    ObjectGuid const g = sCharacterCache->GetCharacterGuidByName(name);
    if (g.IsEmpty()) return "selfplay: no character named " + name + ".";
    uint64 const guid = g.GetCounter();
    {
        std::lock_guard<std::mutex> lk(g_hs_mx);
        g_headless_self.erase(guid);
        g_headless_pending.erase(guid);
    }
    SetRoam(guid, false);
    if (Player* p = ObjectAccessor::FindConnectedPlayer(g))
        if (IsEnabled(guid)) Disable(p);
    Playerbot::Services::SessionMgr().LogoutBot(g);
    TC_LOG_INFO("playerbot.v2", "[selfplay] {} stopped and logged out", name);
    return "selfplay: " + name + " stopped and logged out.";
}

void SelfPlayBoot()
{
    static bool done = false;
    static uint32 first = 0;
    if (done) return;
    uint32 const now = uint32(GameTime::GetGameTime());
    if (!first) { first = now; return; }
    if (now - first < 60) return;
    done = true;
    std::string const list = sConfigMgr->GetStringDefault("Playerbot.SelfPlay.Characters", "");
    std::string cur;
    auto flush = [&]()
    {
        while (!cur.empty() && cur.front() == ' ') cur.erase(cur.begin());
        while (!cur.empty() && cur.back() == ' ') cur.pop_back();
        if (!cur.empty()) TC_LOG_INFO("playerbot.v2", "[selfplay] boot: {}", SelfPlayStart(cur));
        cur.clear();
    };
    for (char ch : list) { if (ch == ',') flush(); else cur += ch; }
    flush();
}

bool VendorYield(uint64 guid, bool low, uint32 now_ms)
{
    struct Y { uint32 start = 0, blocked_until = 0; };
    static std::mutex mx;
    static std::unordered_map<uint64, Y> ys;
    std::lock_guard<std::mutex> lk(mx);
    Y& y = ys[guid];
    if (!low) { y.start = 0; return false; }
    if (y.blocked_until && int32(now_ms - y.blocked_until) < 0) return false;
    y.blocked_until = 0;
    if (!y.start) y.start = now_ms | 1u;
    if (now_ms - y.start > 180000u)
    {
        y.start = 0;
        y.blocked_until = (now_ms + 900000u) | 1u;
        TC_LOG_INFO("playerbot.v2", "[guide_vendor] bot {}: vendor walk for 3 min without selling: guide resumes for 15 min", guid);
        return false;
    }
    return true;
}

void ErrandWait(uint64 guid, uint32 seconds)
{
    std::lock_guard<std::mutex> lk(g_mx);
    g_errand_cooldown[guid] = uint32(GameTime::GetGameTime()) + seconds;
}

void BuildView(Player const* p, GuideView& out)
{
    out.reset();
    if (!p) return;
    uint64 const guid = p->GetGUID().GetCounter();
    std::lock_guard<std::mutex> lk(g_mx);
    if (!g_loaded) LoadLocked();   // first snapshot after start: guides + saved progress (one-time, ~1 s)
    if (!g_ok) return;
    auto pit = g_prog.find(guid);
    if (pit == g_prog.end() || !pit->second.enabled) return;
    Progress& pr = pit->second;
    SaveOnExit save_on_exit{ guid, pr };
    {
        uint32 const t = uint32(GameTime::GetGameTime());
        uint32 const gap = pr.last_seen ? t - pr.last_seen : 0;
        if (gap > 30 && pr.goal_since) pr.goal_since += gap;   // self-bot was off: pause
        pr.last_seen = t;
        // Scoon 2026-12-13: dead or a ghost: the goal clock waits (a corpse run must not time the goal out and skip it).
        NoteLife(p, guid);
        if (!p->IsAlive() && gap <= 30 && pr.goal_since) pr.goal_since += gap;
        // Scoon 2026-12-02: riding / a mount at 40 comes first; the guide's goal clock waits while it runs.
        // Scoon 2026-12-13: bags full / gear breaking: the vendor run comes first (the guide's goal clock waits while it runs).
        if (PickVendorErrand(p, out) || PickErrand(p, out))
        {
            if (gap <= 30 && pr.goal_since && p->IsAlive()) pr.goal_since += gap;   // (dead: paused above already, Scoon 2026-12-13)
            return;
        }
    }

    auto git = g_guides.find(pr.guide);
    if (git == g_guides.end())
    {
        GuideDef const* pick = PickGuide(p);
        if (!pick) { out.active = true; out.allow_native = true; return; }
        pr.guide = pick->id;
        SetStep(guid, pr, 0);
        git = g_guides.find(pr.guide);
    }
    std::string const race = RaceName(p);
    uint32 const now = uint32(GameTime::GetGameTime());

    GuideDef const* gd = &git->second;
    // Scoon 2026-12-13: rewind. A quest the character still holds from an earlier step (its kill / collect / turn-in not done, and no
    // later step of the guide works on it) means the guide ran ahead: a give-up there skipped the quest, and every accept that needs
    // it as a prerequisite counted as "can't take" and was skipped too (Wet at level 9 jumped from Foul Matriarch to Al'Aketh
    // Assassins). Back to that step; a quest given up in the last 20 minutes is left alone. Checked every 10 s.
    if (now - g_rewind_at[guid] >= 10 && pr.step > 0 && pr.step < gd->steps.size())
    {
        g_rewind_at[guid] = now;
        auto later = [&](uint32 q)
        {
            for (size_t si = pr.step; si < gd->steps.size(); ++si)
                for (Goal const& og : gd->steps[si].goals)
                    if (og.quest == q && (og.type == GT::Work || og.type == GT::Turnin)) return true;
            return false;
        };
        for (size_t si = 0; si < pr.step; ++si)
        {
            Step const& s = gd->steps[si];
            if (!FilterOk(p, s.only, race)) continue;
            // Scoon 2026-12-13: a step whose conditions don't hold is skipped straight back over by the loop below: rewinding to it
            // looped every 10 s (Wet: step 40 -> 29 for quest 97970, standing still for 40 minutes).
            bool applies = true;
            for (Cond const& cd : s.when)
                if (!CondOk(p, cd, *gd, uint16(si))) { applies = false; break; }
            for (auto const& [cd, to] : s.skipto)   // a step that jumps on (its skip condition holds) is not held either
                if (CondOk(p, cd, *gd, uint16(si))) { applies = false; break; }
            if (!applies) continue;
            uint32 hit = 0;
            for (Goal const& og : s.goals)
            {
                if (!og.quest || og.optional || (og.type != GT::Work && og.type != GT::Turnin) || !FilterOk(p, og.only, race)) continue;
                QuestStatus const qs = p->GetQuestStatus(og.quest);
                if (qs != QUEST_STATUS_INCOMPLETE && qs != QUEST_STATUS_COMPLETE) continue;
                if (GoalDone(p, og, false) || GaveUp(guid, og.quest, now) || later(og.quest)) continue;
                if (auto nr = g_no_rewind[guid].find(og.quest); nr != g_no_rewind[guid].end() && now < nr->second) continue;
                hit = og.quest;
                break;
            }
            if (!hit) continue;
            // Loop guard: the same quest rewound again within 2 minutes means the guide can't hold that step (it walks straight back
            // past it): the quest is left to the quest log (LogPick works open quests anyway) and not rewound to for 20 minutes.
            static std::unordered_map<uint64, std::pair<uint32, uint32>> last_rewind;   // bot -> (quest, game s); under g_mx
            auto& lr = last_rewind[guid];
            if (lr.first == hit && now - lr.second < 120)
            {
                TC_LOG_INFO("playerbot.v2", "[guide] {} {}: rewinding to step {} for quest {} doesn't hold (it was skipped straight past): the quest "
                            "log works on it, no rewind for 20 min", p->GetName(), gd->id, si + 1, hit);
                g_no_rewind[guid][hit] = now + 1200;
                lr = { 0, 0 };
                break;
            }
            lr = { hit, now };
            TC_LOG_INFO("playerbot.v2", "[guide] {} rewinds {} from step {} to step {}: quest {} from there is still open", p->GetName(),
                        gd->id, pr.step + 1, si + 1, hit);
            SetStep(guid, pr, uint16(si));
            break;
        }
    }
    Step const* st = nullptr;
    int goal_idx = -1;
    for (int guard = 0; guard < 400; ++guard)
    {
        if (pr.step >= gd->steps.size())
        {
            GuideDef const* nx = NextGuide(p, *gd);
            if (!nx)
            {
                out.active = true; out.allow_native = true;   // route finished: native questing
                return;
            }
            TC_LOG_INFO("playerbot.v2", "[guide] {} finished {} -> {}", p->GetName(), gd->id, nx->id);
            pr.guide = nx->id;
            gd = nx;
            SetStep(guid, pr, 0);
            continue;
        }
        // Outleveled the zone mid-guide (3x XP): on to the guide of the chain that fits the level.
        if (gd->max_level && p->GetLevel() > gd->max_level + kOverLevel + 2)
        {
            GuideDef const* nx = NextGuide(p, *gd);
            if (!nx)
            {
                // Strict level cap: the chain has no guide left for this level. The guide that fits the race and level, else native
                // questing (its hubs are level-capped too) - never the outleveled zone's steps.
                GuideDef const* pick = PickGuide(p);
                if (pick && pick != gd)
                    nx = pick;
                else
                {
                    TC_LOG_INFO("playerbot.v2", "[guide] {} (level {}) outleveled {} (levels {}-{}) and no guide fits: native questing",
                                p->GetName(), p->GetLevel(), gd->id, gd->min_level, gd->max_level);
                    out.active = true; out.allow_native = true;
                    return;
                }
            }
            TC_LOG_INFO("playerbot.v2", "[guide] {} (level {}) outleveled {} (levels {}-{}) at step {} -> {}", p->GetName(), p->GetLevel(),
                        gd->id, gd->min_level, gd->max_level, pr.step + 1, nx->id);
            pr.guide = nx->id;
            gd = nx;
            SetStep(guid, pr, 0);
            continue;
        }
        Step const& s = gd->steps[pr.step];
        bool applies = FilterOk(p, s.only, race);
        if (applies)
            for (Cond const& c : s.when)
                if (!CondOk(p, c, *gd, pr.step)) { applies = false; break; }
        if (!applies) { SetStep(guid, pr, uint16(pr.step + 1)); continue; }
        bool jumped = false;
        for (auto const& [c, to] : s.skipto)
            if (CondOk(p, c, *gd, pr.step))
            {
                auto lt = gd->labels.find(to);
                if (lt != gd->labels.end() && lt->second > pr.step) { SetStep(guid, pr, lt->second); jumped = true; }
                break;
            }
        if (jumped) continue;
        goal_idx = -1;
        for (size_t i = 0; i < s.goals.size() && i < 64; ++i)
        {
            Goal const& g = s.goals[i];
            uint64 const bit = uint64(1) << i;
            if (pr.done_mask & bit) continue;
            if (g.optional || !FilterOk(p, g.only, race) || GoalDone(p, g, false)) { pr.done_mask |= bit; continue; }
            goal_idx = int(i);
            break;
        }
        if (goal_idx < 0) { SetStep(guid, pr, uint16(pr.step + 1)); continue; }
        // A goal the character has been on for too long is given up (mob gone, npc missing on this server, unreachable spot).
        if (pr.cur_goal != goal_idx) { pr.cur_goal = goal_idx; pr.goal_since = now; }
        else if (now - pr.goal_since > GoalTimeoutSec(s.goals[goal_idx].type))
        {
            Goal const& g = s.goals[goal_idx];
            TC_LOG_INFO("playerbot.v2", "[guide] {} gave up {} step {} goal {} ({} quest {} npc {}) after {} s",
                        p->GetName(), gd->id, pr.step, goal_idx, g.t, g.quest, g.npc, now - pr.goal_since);
            pr.done_mask |= uint64(1) << goal_idx;
            pr.cur_goal = -1;
            NoteGaveUp(guid, g.quest, now);
            continue;
        }
        st = &s;
        break;
    }
    if (!st || goal_idx < 0) { out.active = true; out.allow_native = true; return; }

    Goal const& g = st->goals[goal_idx];
    out.active = true;
    out.gen = pr.gen; out.step = pr.step; out.goal = uint8(goal_idx);
    out.quest = g.quest; out.npc = g.npc; out.object = g.object; out.item = g.item; out.node = g.node;
    Pos pos = g.pos;
    out.use_goal = g.type == GT::Work && g.t == "use";
    switch (g.type)
    {
        case GT::Accept:
            out.act = GuideAct::Accept;
            // Scoon 2026-12-01: a few levels short of the quest (GoalDone keeps it open up to 3 levels): grind until the level is
            // there, natively, with the goal's timer held (it would have given the quest up after 6 minutes).
            if (Quest const* qt = sObjectMgr->GetQuestTemplate(g.quest))
                if (!p->SatisfyQuestMinLevel(qt, false))
                {
                    out.act = GuideAct::Grind;
                    out.allow_native = true;
                    pos.ok = false;
                    pr.goal_since = now;
                }
            break;
        case GT::Turnin:
            // Not complete yet: work on it.
            out.act = p->GetQuestStatus(g.quest) == QUEST_STATUS_INCOMPLETE ? GuideAct::Work : GuideAct::Turnin;
            if (out.act == GuideAct::Work) pos.ok = false;
            break;
        case GT::Work: out.act = GuideAct::Work; break;
        case GT::Goto: out.act = GuideAct::Goto; break;
        case GT::Train:
        {
            out.act = GuideAct::Train;
            Cand const* best = nullptr;
            float bd = 0.f;
            for (Cand const& c : g.cand)
            {
                if (c.class_mask && !(c.class_mask & (1u << p->GetClass()))) continue;
                if (c.faction && c.faction != MyFaction(p)) continue;
                if (!c.pos.ok) continue;
                float const d = c.pos.map == p->GetMapId() ? p->GetExactDist2dSq(c.pos.x, c.pos.y) : 1e12f;
                if (!best || d < bd) { best = &c; bd = d; }
            }
            if (!best)
            {
                // Scoon 2026-12-01: a profession trainer goal (Polestar "train" with a skill, e.g. Cooking at Gremlock Pilsnor) names
                // one npc and no class candidates: go to that npc (it was skipped, and a quest that needs the skill stalled).
                if (g.npc && g.pos.ok) { out.npc = g.npc; break; }
                pr.done_mask |= uint64(1) << goal_idx; out.act = GuideAct::None; break;
            }
            out.npc = best->npc; pos = best->pos;
            break;
        }
        case GT::GetFp: out.act = GuideAct::GetFp; break;
        case GT::Fly: out.act = GuideAct::Fly; pos.ok = false; break;
        case GT::SetHome: out.act = GuideAct::SetHome; break;
        case GT::Abandon: out.act = GuideAct::Abandon; pos.ok = false; break;
        case GT::Level: out.act = GuideAct::Grind; out.allow_native = true; pos.ok = false; break;
        case GT::Buy:
            out.act = GuideAct::Buy;
            out.count = std::max<uint32>(1, g.count) - std::min<uint32>(std::max<uint32>(1, g.count), p->GetItemCount(g.item, false));
            break;
        default: out.act = GuideAct::None; break;
    }
    // Scoon 2026-12-01: an item the quest still needs that the character can make (Beer Basted Boar Ribs: a cooking recipe it knows,
    // the ribs and the malt in its bags): the recipe and the spell focus (a fire) it needs, for idle:guide_follow to craft it.
    if (out.act == GuideAct::Work && out.quest)
        if (Quest const* qt = sObjectMgr->GetQuestTemplate(out.quest))
            for (QuestObjective const& ob : qt->Objectives)
            {
                if (out.craft_spell) break;
                if (ob.Type != QUEST_OBJECTIVE_ITEM || ob.ObjectID <= 0 || p->IsQuestObjectiveComplete(out.quest, ob.ID)) continue;
                for (auto const& [spell_id, ps] : p->GetSpellMap())
                {
                    if (ps.state == PLAYERSPELL_REMOVED || ps.disabled) continue;
                    SpellInfo const* si = sSpellMgr->GetSpellInfo(spell_id, DIFFICULTY_NONE);
                    if (!si) continue;
                    bool makes = false;
                    for (SpellEffectInfo const& e : si->GetEffects())
                        if (e.Effect == SPELL_EFFECT_CREATE_ITEM && e.ItemType == uint32(ob.ObjectID)) { makes = true; break; }
                    if (!makes) continue;
                    bool reagents = true;
                    for (size_t i = 0; i < si->Reagent.size(); ++i)
                        if (si->Reagent[i] > 0 && si->ReagentCount[i] > 0 && !p->HasItemCount(uint32(si->Reagent[i]), uint32(si->ReagentCount[i])))
                        { reagents = false; break; }
                    if (!reagents) continue;
                    out.craft_spell = spell_id;
                    out.craft_focus = si->RequiresSpellFocus;
                    break;
                }
            }
    if (pos.ok)
    {
        out.has_pos = true; out.map = pos.map; out.x = pos.x; out.y = pos.y; out.z = pos.z;
        if (!pos.has_z)
        {
            out.z = p->GetPositionZ();
            if (pos.map == p->GetMapId() && p->GetMap() && p->GetExactDist2d(pos.x, pos.y) < 500.f)
            {
                float const h = p->GetMap()->GetHeight(p->GetPhaseShift(), pos.x, pos.y, p->GetPositionZ() + 100.f, true, 300.f);
                if (h > INVALID_HEIGHT) out.z = h;
            }
        }
    }
    if (out.act == GuideAct::Work)
        for (auto const& sp : g.spots)
            if (g.pos.map == p->GetMapId()) out.spots.push_back(sp);

    // Quests the native accept rules may take: the guide's accepts from here to 15 steps on, for this character.
    for (size_t si = pr.step; si < gd->steps.size() && si < size_t(pr.step) + 15; ++si)
    {
        Step const& s = gd->steps[si];
        if (!FilterOk(p, s.only, race)) continue;
        for (Goal const& og : s.goals)
            if (og.type == GT::Accept && og.quest && FilterOk(p, og.only, race)) out.offer_ok.push_back(og.quest);
    }
    // Quests the objective picker prefers: what this step works on or hands in.
    for (Goal const& og : st->goals)
        if (og.quest && (og.type == GT::Work || og.type == GT::Turnin) && FilterOk(p, og.only, race)) out.focus.push_back(og.quest);
    std::sort(out.offer_ok.begin(), out.offer_ok.end());
    out.offer_ok.erase(std::unique(out.offer_ok.begin(), out.offer_ok.end()), out.offer_ok.end());
    std::sort(out.focus.begin(), out.focus.end());
    out.focus.erase(std::unique(out.focus.begin(), out.focus.end()), out.focus.end());
}

void MarkGoalDone(uint64 guid, uint32 gen, uint16 step, uint8 goal)
{
    std::lock_guard<std::mutex> lk(g_mx);
    auto it = g_prog.find(guid);
    if (it == g_prog.end() || it->second.gen != gen || it->second.step != step || goal >= 64) return;
    it->second.done_mask |= uint64(1) << goal;
    // A goal marked from idle:guide_follow is a give-up when its quest is still open; the rewind skips it for 20 minutes.
    auto git = g_guides.find(it->second.guide);
    if (git != g_guides.end() && step < git->second.steps.size() && goal < git->second.steps[step].goals.size())
        NoteGaveUp(guid, git->second.steps[step].goals[goal].quest, uint32(GameTime::GetGameTime()));
}

std::string Enable(Player* p, std::string const& guide_id)
{
    if (!EnsureLoaded()) return "Guide tables are missing: import scoon_polestar_guides.sql into the world database, then `.playerbot self guide reload`.";
    std::lock_guard<std::mutex> lk(g_mx);
    uint64 const guid = p->GetGUID().GetCounter();
    Progress& pr = g_prog[guid];
    if (!guide_id.empty())
    {
        if (!g_guides.count(guide_id)) return "No guide called " + guide_id + ".";
        if (pr.guide != guide_id) { pr.guide = guide_id; pr.step = 0; }
    }
    else if (pr.guide.empty() || !g_guides.count(pr.guide) ||
             (g_guides[pr.guide].max_level && p->GetLevel() > g_guides[pr.guide].max_level + kPickOverLevel))
    {
        // No saved guide, or the saved one is outleveled (strict level cap): the guide for the race and level.
        GuideDef const* pick = PickGuide(p);
        if (!pick) return Trinity::StringFormat("No leveling guide fits level {}. Use `.playerbot self quest on` for questing in level-fitting zones.", p->GetLevel());
        pr.guide = pick->id; pr.step = 0;
    }
    pr.enabled = true;
    pr.done_mask = 0; pr.cur_goal = -1; ++pr.gen;
    SaveLocked(guid, pr);
    GuideDef const& gd = g_guides[pr.guide];
    return Trinity::StringFormat("Guide ON: {} (levels {}-{}), step {}/{}.", gd.id, gd.min_level, gd.max_level, pr.step + 1, gd.steps.size());
}

std::string Disable(Player* p)
{
    std::lock_guard<std::mutex> lk(g_mx);
    uint64 const guid = p->GetGUID().GetCounter();
    auto it = g_prog.find(guid);
    if (it == g_prog.end() || !it->second.enabled) return "Guide is off.";
    it->second.enabled = false;
    SaveLocked(guid, it->second);
    return "Guide OFF (progress kept; `.playerbot self guide on` resumes).";
}

std::string Skip(Player* p)
{
    std::lock_guard<std::mutex> lk(g_mx);
    uint64 const guid = p->GetGUID().GetCounter();
    auto it = g_prog.find(guid);
    if (it == g_prog.end() || !it->second.enabled) return "Guide is off.";
    Progress& pr = it->second;
    auto git = g_guides.find(pr.guide);
    if (git == g_guides.end()) return "No guide picked yet.";
    if (pr.cur_goal >= 0)
    {
        int const g = pr.cur_goal;
        pr.done_mask |= uint64(1) << g;
        pr.cur_goal = -1;
        return Trinity::StringFormat("Skipped goal {} of step {}.", g + 1, pr.step + 1);
    }
    SetStep(guid, pr, uint16(pr.step + 1));
    pr.dirty = false;
    SaveLocked(guid, pr);
    return Trinity::StringFormat("Skipped to step {}.", pr.step + 1);
}

std::string Status(Player const* p)
{
    GuideView v;
    BuildView(p, v);
    std::lock_guard<std::mutex> lk(g_mx);
    uint64 const guid = p->GetGUID().GetCounter();
    auto it = g_prog.find(guid);
    if (it == g_prog.end() || !it->second.enabled) return "Guide is off. `.playerbot self guide on` picks the guide for your race and level.";
    Progress const& pr = it->second;
    auto git = g_guides.find(pr.guide);
    if (git == g_guides.end()) return "Guide on, none fits this character (native questing).";
    GuideDef const& gd = git->second;
    std::string line = Trinity::StringFormat("Guide {} step {}/{}", gd.id, pr.step + 1, gd.steps.size());
    if (pr.step < gd.steps.size())
    {
        Step const& s = gd.steps[pr.step];
        line += " \"" + s.title + "\"";
        if (pr.cur_goal >= 0 && size_t(pr.cur_goal) < s.goals.size())
        {
            Goal const& g = s.goals[pr.cur_goal];
            line += Trinity::StringFormat(" | goal {}/{}: {} quest {} npc {}", pr.cur_goal + 1, s.goals.size(), g.t, g.quest, v.npc ? v.npc : g.npc);
            if (v.has_pos)
                line += Trinity::StringFormat(" at map {} ({:.0f}, {:.0f}, {:.0f}), {:.0f} y away", v.map, v.x, v.y, v.z,
                                              v.map == p->GetMapId() ? p->GetExactDist2d(v.x, v.y) : -1.f);
        }
    }
    else
        line += " (finished: native questing)";
    if (v.allow_native) line += " [native questing]";
    return line;
}

} // namespace Playerbot::Guide
