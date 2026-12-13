// GuideRules - idle:guide_follow (Scoon's Polestar patch). Drives a character with a Polestar guide on (Bot/Guide) to the
// current goal of its leveling guide: walks to the quest giver / ender / trainer / flight master / spot, takes and hands
// in the guide's quests, learns from the trainer, picks up flight paths, binds the hearthstone and takes the guide's
// flights. Kill / collect / use goals are walked to; the native quest and combat rules do the work there (the objective
// picker prefers the guide's quests, and the offer scan only shows the guide's quests).
//
// Priority 699: below quest_accept (701) / quest_turnin (702), which grab an in-range offer or turn-in first, and above
// pursue_quest_goal (698), so the guide decides where the character goes next.

#include "Bot/IdleRule.h"
#include "Group/GroupSnapshot.h"
#include "Bot/BotAI.h"
#include "Bot/BotSnapshotView.h"
#include "Bot/BotIntentEmitter.h"
#include "Bot/ClassicUpkeep.h"
#include "Bot/Guide/GuideFollower.h"
#include "Bot/Guide/GuideView.h"
#include "Bot/BotSnapshot.h"
#include "Bot/States/MaintainHelpers.h"
#include "Travel/RegionMapper.h"
#include "UnitDefines.h"
#include "Log.h"
#include "Services.h"
#include "StringFormat.h"
#include "ItemTemplate.h"
#include "CreatureData.h"
#include "GameObjectData.h"
#include "ObjectMgr.h"
#include "Bot/QuestObjectiveLocations.h"
#include "Bot/BotRegistry.h"
#include <cmath>
#include <limits>
#include <mutex>
#include <unordered_map>

namespace Playerbot {

namespace {

// Scoon 2026-12-13: a goal done / given up. A quest-log view (no guide goal) marks the quest instead: left alone for 20 minutes.
// Scoon 2026-12-13: how near the bot walks before it attacks. Melee (warrior, rogue, paladin, death knight, a druid in cat / bear
// form) 5 y; hunters 30; other casters 26.
float GuidePullReach(BotSnapshotView const& s)
{
    uint8 const cls = s.cls();
    if (cls == CLASS_WARRIOR || cls == CLASS_ROGUE || cls == CLASS_PALADIN || cls == CLASS_DEATH_KNIGHT) return 5.f;
    if (cls == CLASS_DRUID && (s.has_aura(768) || s.has_aura(5487) || s.has_aura(9634))) return 5.f;
    return cls == CLASS_HUNTER ? 30.f : 26.f;
}

void GuideMark(uint64 guid, GuideView const& v)
{
    if (v.log_mode) Guide::LogGaveUp(guid, v.quest);
    else Guide::MarkGoalDone(guid, v.gen, v.step, v.goal);
}

// Scoon 2026-12-13: a give-up clock stamped before the bot was last seen dead (a corpse run, a spirit healer) restarts now: the time
// spent dead is not time spent looking for the mob / npc.
void DeathPause(uint64 guid, uint32& stamp, uint32 now_ms)
{
    uint32 const dead_ms = Guide::LastDeadMs(guid);
    if (stamp && dead_ms && int32(dead_ms - stamp) > 0) stamp = now_ms | 1u;
}

constexpr float kUseRange = 4.5f;    // accept / turn in / train / bind / flight master: emit inside this

struct Found { bool ok = false; ObjectGuid guid; float x = 0.f, y = 0.f, z = 0.f; };

Found FindNpc(BotSnapshotView const& s, uint32 entry)
{
    Found f;
    if (!entry) return f;
    float bx, by, bz; s.position(bx, by, bz);
    float best = std::numeric_limits<float>::max();
    for (auto const& u : s.raw().combat.nearby_friends)
    {
        if (u.entry != entry) continue;
        float const d = (u.x - bx) * (u.x - bx) + (u.y - by) * (u.y - by);
        if (d < best) { best = d; f.ok = true; f.guid = u.guid; f.x = u.x; f.y = u.y; f.z = u.z; }
    }
    return f;
}

Found FindObject(BotSnapshotView const& s, uint32 entry)
{
    Found f;
    if (!entry) return f;
    float bx, by, bz; s.position(bx, by, bz);
    float best = std::numeric_limits<float>::max();
    for (auto const& o : s.raw().world_objects.nearby_objects)
    {
        if (o.entry != entry) continue;
        float const d = (o.x - bx) * (o.x - bx) + (o.y - by) * (o.y - by);
        if (d < best) { best = d; f.ok = true; f.guid = o.guid; f.x = o.x; f.y = o.y; f.z = o.z; }
    }
    return f;
}

float Dist2d(BotSnapshotView const& s, float x, float y)
{
    float bx, by, bz; s.position(bx, by, bz);
    return std::sqrt((x - bx) * (x - bx) + (y - by) * (y - by));
}

// Walk toward a point: the travel graph for another map / landmass or a long trip (flights, boats, trams), the chunked
// walk for a same-map trip, a plain path for the last leg.
// Places the guide could not reach (a wedge on the walk there: cliff, cave wall, no mesh): skipped for 3 minutes so the bot takes
// the next spot / mob / object instead of standing at the wall until the goal times out. Key: bot, 8 y cell.
std::mutex g_dest_mx;
std::unordered_map<uint64, std::unordered_map<uint64, uint32>> g_dest_skip;

uint64 DestCell(float x, float y)
{
    return (uint64(uint32(int32(std::floor(x / 8.f)))) << 32) | uint64(uint32(int32(std::floor(y / 8.f))));
}

void GuideDestSkip(uint64 bot, float x, float y, uint32 now_ms)
{
    std::lock_guard<std::mutex> lk(g_dest_mx);
    auto& m = g_dest_skip[bot];
    if (m.size() > 64) m.clear();
    m[DestCell(x, y)] = (now_ms + 180000u) | 1u;
}

bool GuideDestSkipped(uint64 bot, float x, float y, uint32 now_ms)
{
    std::lock_guard<std::mutex> lk(g_dest_mx);
    auto b = g_dest_skip.find(bot);
    if (b == g_dest_skip.end()) return false;
    auto it = b->second.find(DestCell(x, y));
    return it != b->second.end() && int32(it->second - now_ms) > 0;
}

bool WalkTo(BotSnapshotView const& s, BotAI& ai, BotIntentEmitter& emit, uint32 map, float x, float y, float z,
            char const* tag, uint32 now_ms)
{
    float bx, by, bz; s.position(bx, by, bz);
    bool const other_land = map != s.map_id()
        || ::Playerbot::V2::Travel::RegionForPosition(s.map_id(), bx, by) != ::Playerbot::V2::Travel::RegionForPosition(map, x, y);
    float const d = map == s.map_id() ? std::sqrt((x - bx) * (x - bx) + (y - by) * (y - by)) : 1e9f;
    if (other_land || d > 900.f)
    {
        if (States::DriveTravelPlanTo(s, ai, emit, bx, by, bz, map, x, y, z, /*quest_goal=*/false))
        {
            ai.set_last_rule_fired(tag);
            return true;
        }
        if (other_land) return false;   // no route there: the goal times out and the guide moves on
    }
    // Scoon 2026-12-13: the walk went straight through mob camps on the way and pulled them. The snapshot build paths to the spot
    // noted here and, when idle hostile mobs sit on that path, offers a side point clear of them (Guide::PlanWalkDetour): walk
    // there first. The build drops the point once reached (5 y) or after 25 s; here it is only followed while it is 5 y+ off.
    if (s.raw().guide.active && map == s.map_id())
    {
        ::Playerbot::Guide::NoteWalk(s.guid().GetCounter(), map, x, y, z);
        GuideView const& gv = s.raw().guide;
        if (gv.det_set && std::fabs(gv.det_for_x - x) < 8.f && std::fabs(gv.det_for_y - y) < 8.f && Dist2d(s, gv.det_x, gv.det_y) > 5.f)
        {
            emit.move_to(gv.det_x, gv.det_y, gv.det_z, /*run*/ true);
            ai.set_last_rule_fired(tag);
            return true;
        }
    }
    // Scoon 2026-12-02: a long walk on its own mount: mount up first (once per 10 s at most).
    if (d > 80.f && !s.is_mounted() && s.best_mount_spell() && !s.in_combat() && !s.is_in_instance() && s.raw().self_bot)
    {
        static std::mutex mount_mx;
        static std::unordered_map<uint64, uint32> mount_last;
        bool due = false;
        {
            std::lock_guard<std::mutex> lk(mount_mx);
            uint32& t = mount_last[s.guid().GetCounter()];
            if (!t || now_ms - t > 10000u) { t = now_ms | 1u; due = true; }
        }
        if (due && emit.mount_appropriate()) { ai.set_last_rule_fired(tag); return true; }
    }
    if (d > 250.f)
        return States::ChunkedWalkToward(s, ai, emit, x, y, z, tag, now_ms);
    // Scoon 2026-12-02: no-progress check of its own. The anchor wedge check never tripped while the path to a spot under a cliff
    // failed every try (path_fail NoPath, move_lock backoff): the bot shuffled at the edge and the goal ran its full timeout. Now:
    // if 45 s of walking toward the same place has not brought it 5 y closer, the place is skipped for 3 minutes.
    bool no_progress = false;
    if (d > 10.f)
    {
        struct Prog { float tx = 0, ty = 0, best = 0; uint32 since = 0; };
        static std::mutex prog_mx;
        static std::unordered_map<uint64, Prog> progs;
        std::lock_guard<std::mutex> lk(prog_mx);
        Prog& p = progs[s.guid().GetCounter()];
        float const moved = std::sqrt((p.tx - x) * (p.tx - x) + (p.ty - y) * (p.ty - y));
        // Scoon 2026-12-13: dead since the walk began: a new baseline (it walks from the graveyard / the corpse now).
        uint32 since_before = p.since;
        DeathPause(s.guid().GetCounter(), since_before, now_ms);
        if (since_before != p.since) p.since = 0;
        if (!p.since || moved > 10.f || now_ms - p.since > 120000u)
            p = Prog{ x, y, d, now_ms | 1u };
        else if (d < p.best - 5.f) { p.best = d; p.since = now_ms | 1u; }
        else if (now_ms - p.since > 45000u) { no_progress = true; p.since = 0; }
    }
    if (no_progress || ai.check_anchor_wedge(tag, s.path_blocked_count(), now_ms))
    {
        // Scoon 2026-12-01: can't get there. Skip the place for 3 minutes; the next tick picks another spot / mob / object.
        GuideDestSkip(s.guid().GetCounter(), x, y, now_ms);
        TC_LOG_INFO("playerbot.v2", "[guide_stuck] {} {} cannot reach ({:.0f},{:.0f}): skipped for 3 min", s.name(), tag, x, y);
        return false;
    }
    emit.move_to(x, y, z, /*run*/ true);
    ai.set_last_rule_fired(tag);
    return true;
}

// [guide_step] lines: at most one per character per 5 s.
bool GuideLogDue(uint64 guid, uint32 now_ms)
{
    static std::mutex mx;
    static std::unordered_map<uint64, uint32> last;
    std::lock_guard<std::mutex> lk(mx);
    uint32& t = last[guid];
    if (t && now_ms - t < 5000u) return false;
    t = now_ms | 1u;
    return true;
}

// Quest objects the bot stood at without getting them: skipped for a while (key: bot, object guid).
struct ObjNear { uint32 since = 0, skip_until = 0; };
std::mutex g_obj_mx;
std::unordered_map<uint64, std::unordered_map<uint64, ObjNear>> g_obj_near;

void GuideObjectNear(uint64 bot, uint64 obj, uint32 now_ms)
{
    std::lock_guard<std::mutex> lk(g_obj_mx);
    ObjNear& n = g_obj_near[bot][obj];
    if (!n.since || now_ms - n.since > 60000u) n.since = now_ms | 1u;
    else if (now_ms - n.since > 15000u) { n.skip_until = (now_ms + 180000u) | 1u; n.since = 0; }
}

bool GuideObjectSkipped(uint64 bot, uint64 obj, uint32 now_ms)
{
    std::lock_guard<std::mutex> lk(g_obj_mx);
    auto b = g_obj_near.find(bot);
    if (b == g_obj_near.end()) return false;
    auto o = b->second.find(obj);
    return o != b->second.end() && o->second.skip_until && int32(o->second.skip_until - now_ms) > 0;
}


// [guide_work] Name quest=.. branch=.. entry=.. dist=..: what the Work step does, at most every 5 s per bot.
void GuideWorkLog(BotSnapshotView const& s, GuideView const& v, char const* branch, uint32 entry, float dist, uint32 now_ms)
{
    static std::mutex mx;
    static std::unordered_map<uint64, uint32> last;
    {
        std::lock_guard<std::mutex> lk(mx);
        uint32& t = last[s.guid().GetCounter()];
        if (t && now_ms - t < 5000u) return;
        t = now_ms | 1u;
    }
    TC_LOG_INFO("playerbot.v2", "[guide_work] {} quest={} step={} goal={} branch={} entry={} dist={:.1f}", s.name(), v.quest, v.step,
                uint32(v.goal), branch, entry, dist);
}

// Go to the npc / object of the goal and run `act` on it once in range. Returns whether the tick was used.
template <typename Act>
bool AtTarget(BotSnapshotView const& s, BotAI& ai, BotIntentEmitter& emit, GuideView const& v, char const* tag, uint32 now_ms, Act&& act)
{
    Found f = FindNpc(s, v.npc);
    if (!f.ok) f = FindObject(s, v.object);
    // Scoon 2026-12-13: the npc / object seen lately stays the target for a minute. It dropped out of the nearby list at the edge of its
    // range and the walk went to the guide's (or the spawn table's) spot instead, then it came back in view: Wet walked back and forth.
    {
        struct Seen { uint32 npc = 0, object = 0; Found f; uint32 at = 0; };
        static std::mutex seen_mx;
        static std::unordered_map<uint64, Seen> seen;
        std::lock_guard<std::mutex> lk(seen_mx);
        Seen& e = seen[s.guid().GetCounter()];
        if (f.ok) e = Seen{ v.npc, v.object, f, now_ms | 1u };
        else if (e.at && e.npc == v.npc && e.object == v.object && now_ms - e.at < 60000u) f = e.f;
    }
    if (f.ok)
    {
        float const d = Dist2d(s, f.x, f.y);
        // Scoon 2026-12-13: the last approach. Within 30 y of it for 6 s and still not in reach: the navmesh has no way to its spot
        // (an npc inside a hut whose floor isn't meshed: path_fail NoPath, dstpoly=0, the bot shuffling at the edge). A straight move,
        // as a player would walk in. 40 s of that and still not there: given up (the quest log / guide picks again).
        bool direct = false, give_up = false;
        if (d > kUseRange && d <= 30.f)
        {
            static std::mutex near_mx;
            static std::unordered_map<uint64, std::pair<ObjectGuid, uint32>> near_since;
            std::lock_guard<std::mutex> lk(near_mx);
            auto& e = near_since[s.guid().GetCounter()];
            DeathPause(s.guid().GetCounter(), e.second, now_ms);
            if (e.first != f.guid || !e.second) e = { f.guid, now_ms | 1u };
            else if (now_ms - e.second > 40000u) { give_up = true; e = { ObjectGuid::Empty, 0 }; }
            else if (now_ms - e.second > 6000u) direct = true;
        }
        if (give_up)
        {
            TC_LOG_INFO("playerbot.v2", "[guide_step] {} {} quest={} target={}: 40 s within 30 y and never in reach, given up", s.name(), tag,
                        v.quest, f.guid.GetEntry());
            if (v.vendor_errand) Guide::VendorErrandFailed(s.guid().GetCounter(), f.x, f.y);
            else if (v.errand) Guide::ErrandFailed(s.guid().GetCounter());
            else GuideMark(s.guid().GetCounter(), v);
            return true;
        }
        if (direct)
        {
            if (GuideLogDue(s.guid().GetCounter(), now_ms))
                TC_LOG_INFO("playerbot.v2", "[guide_step] {} {} quest={} target={} dist={:.1f}: no path in, walking straight to it", s.name(), tag,
                            v.quest, f.guid.GetEntry(), d);
            emit.move_to(f.x, f.y, f.z, /*run*/ true, /*direct*/ true);
            ai.set_last_rule_fired(tag);
            return true;
        }
        if (d <= kUseRange)
        {
            emit.face_target(f.guid);
            act(f.guid);
            if (GuideLogDue(s.guid().GetCounter(), now_ms))
                TC_LOG_INFO("playerbot.v2", "[guide_step] {} {} quest={} target={} dist={:.1f}", s.name(), tag, v.quest, f.guid.GetEntry(), d);
            ai.grant_detour(s.published_at_ms());
            ai.set_last_rule_fired(tag);
            return true;
        }
        return WalkTo(s, ai, emit, s.map_id(), f.x, f.y, f.z, tag, now_ms);
    }
    if (!v.has_pos) return false;
    if (v.map == s.map_id() && Dist2d(s, v.x, v.y) < 6.f)
    {
        // Scoon 2026-12-01: at the spot and nobody there (npc dead, despawned, not on this server): give it a minute, then mark the
        // goal done and move on (was the 6 minute goal timeout, standing still).
        static std::mutex mx;
        static std::unordered_map<uint64, std::pair<uint64, uint32>> since;   // bot -> (goal key, first ms)
        uint64 const key = (uint64(v.gen) << 24) ^ (uint64(v.step) << 8) ^ uint64(v.goal);
        bool give_up = false;
        {
            std::lock_guard<std::mutex> lk(mx);
            auto& e = since[s.guid().GetCounter()];
            DeathPause(s.guid().GetCounter(), e.second, now_ms);   // Scoon 2026-12-13
            if (e.first != key || !e.second) e = { key, now_ms | 1u };
            else if (now_ms - e.second > 60000u) { give_up = true; e = { 0, 0 }; }
        }
        if (give_up)
        {
            TC_LOG_INFO("playerbot.v2", "[guide_step] {} {} quest={} npc={} object={}: nobody there for 60 s, goal skipped", s.name(), tag, v.quest, v.npc, v.object);
            if (v.vendor_errand) Guide::VendorErrandFailed(s.guid().GetCounter(), v.x, v.y);
            else if (v.errand) Guide::ErrandFailed(s.guid().GetCounter());
            else GuideMark(s.guid().GetCounter(), v);
            return true;
        }
        if (GuideLogDue(s.guid().GetCounter(), now_ms))
            TC_LOG_INFO("playerbot.v2", "[guide_step] {} {} quest={} npc={} object={}: at the spot, nobody there", s.name(), tag, v.quest, v.npc, v.object);
        return true;   // wait here (the native walkers are off while the guide steers)
    }
    return WalkTo(s, ai, emit, v.map, v.x, v.y, v.z, tag, now_ms);
}

bool GuideFollowGate(BotSnapshotView const& s, BotAI& ai, GroupSnapshotView const&, uint32)
{
    GuideView const& v = s.raw().guide;
    if (!v.active || v.act == GuideAct::None || v.act == GuideAct::Grind) return false;
    if (!s.is_alive() || s.is_ghost()) return false;   // Scoon 2026-12-13: dead / a ghost: State_Dead's corpse run drives
    if (s.in_combat() || s.is_casting()) return false;
    if (s.is_in_dungeon()) return false;
    if (ai.in_profession_mode(s.published_at_ms())) return false;
    if (Classic::RecoverBeforeWalking(s)) return false;   // eat / drink / heal before walking on
    // Scoon 2026-12-01 (overnight check 1): bags full / gear breaking: the guide stands aside so the native vendor walk takes the bot
    // to sell and repair (it lives in the quest cascade, which is off while the guide steers). Seen: bags at 0 free, quest 320's
    // start item could not be given, the accept looped for 6 minutes and was given up.
    if (Guide::VendorYield(s.guid().GetCounter(), false, s.published_at_ms()))   // Scoon 2026-12-13: the guide does its own vendor runs
        return false;   // Scoon 2026-12-02: at most 3 minutes of vendor walk, then the guide again for 15 (VendorYield)
    return true;
}

// Scoon 2026-12-02: a vendor within 30 y on a town step (pick-up, turn-in, trainer, inn, flight master, buy): walk over, sell the greys,
// repair, and buy the biggest bag it sells when a bag slot is empty or its smallest bag is smaller (and the bag costs at most a quarter
// of the gold). Once per vendor per 10 minutes. Bags filled up and the bot left town with them full; at level 11 it carried no bags.
bool TownVendorVisit(BotSnapshotView const& s, BotAI& ai, BotIntentEmitter& emit, uint32 now_ms)
{
    static std::mutex mx;
    static std::unordered_map<uint64, std::unordered_map<uint64, uint32>> visited;   // bot -> vendor guid -> next ms
    uint64 const bot = s.guid().GetCounter();
    float bx, by, bz; s.position(bx, by, bz);
    NearbyUnit const* vendor = nullptr;
    float vd = 30.f * 30.f;
    for (auto const& u : s.raw().combat.nearby_friends)
    {
        if (!u.guid.IsCreature()) continue;
        VendorItemData const* items = sObjectMgr->GetNpcVendorItemList(u.entry);
        if (!items || items->m_items.empty()) continue;
        {
            std::lock_guard<std::mutex> lk(mx);
            auto b = visited.find(bot);
            if (b != visited.end())
            {
                auto it = b->second.find(u.guid.GetCounter());
                if (it != b->second.end() && int32(it->second - now_ms) > 0) continue;
            }
        }
        float const d = (u.x - bx) * (u.x - bx) + (u.y - by) * (u.y - by);
        if (d < vd) { vd = d; vendor = &u; }
    }
    if (!vendor) return false;
    // The bag to buy, if any.
    uint32 bag_item = 0, bag_slots = 0;
    uint32 const want_more_than = s.has_empty_bag_slot() ? 0u : uint32(s.smallest_bag_capacity());
    if (s.has_empty_bag_slot() || want_more_than > 0)
        if (VendorItemData const* items = sObjectMgr->GetNpcVendorItemList(vendor->entry))
            for (VendorItem const& vi : items->m_items)
            {
                ItemTemplate const* t = sObjectMgr->GetItemTemplate(vi.item);
                if (!t || t->GetClass() != ITEM_CLASS_CONTAINER || t->GetSubClass() != ITEM_SUBCLASS_CONTAINER) continue;
                if (vi.ExtendedCost) continue;
                uint32 const slots = t->GetContainerSlots();
                if (slots <= want_more_than || slots <= bag_slots) continue;
                if (s.gold() <= 0 || uint64(t->GetBuyPrice()) * 4 > uint64(s.gold())) continue;
                bag_item = vi.item; bag_slots = slots;
            }
    if (vd > kUseRange * kUseRange)
        return WalkTo(s, ai, emit, s.map_id(), vendor->x, vendor->y, vendor->z, "idle:guide_town_vendor", now_ms);
    emit.face_target(vendor->guid);
    emit.vendor_sell_trash(vendor->guid);
    if (s.lowest_equipped_durability_pct() < 100) emit.repair_all(vendor->guid);
    if (bag_item) emit.vendor_buy_by_entry(vendor->guid, bag_item, 1);
    TC_LOG_INFO("playerbot.v2", "[guide_vendor] {} at vendor {}: sells greys, repairs{}", s.name(), vendor->entry,
                bag_item ? Trinity::StringFormat(", buys bag {} ({} slots)", bag_item, bag_slots) : std::string());
    {
        std::lock_guard<std::mutex> lk(mx);
        auto& m = visited[bot];
        if (m.size() > 32) m.clear();
        m[vendor->guid.GetCounter()] = (now_ms + 600000u) | 1u;
    }
    ai.set_last_rule_fired("idle:guide_town_vendor");
    return true;
}

bool GuideFollowFire(BotSnapshotView const& s, BotAI& ai, GroupSnapshotView const&, BotIntentEmitter& emit, uint32 now_ms)
{
    GuideView const& v = s.raw().guide;
    uint64 const guid = s.guid().GetCounter();
    if (v.act == GuideAct::Accept || v.act == GuideAct::Turnin || v.act == GuideAct::Train || v.act == GuideAct::SetHome
        || v.act == GuideAct::GetFp || v.act == GuideAct::Buy)
        if (TownVendorVisit(s, ai, emit, now_ms))
            return true;
    switch (v.act)
    {
        case GuideAct::Accept:
            return AtTarget(s, ai, emit, v, "idle:guide_accept", now_ms, [&](ObjectGuid g) { emit.accept_quest(g, v.quest); });
        case GuideAct::Turnin:
            return AtTarget(s, ai, emit, v, "idle:guide_turnin", now_ms, [&](ObjectGuid g) { emit.complete_quest(g, v.quest, 0xFF); });
        case GuideAct::Train:
            return AtTarget(s, ai, emit, v, "idle:guide_train", now_ms, [&](ObjectGuid g)
            {
                emit.trainer_buy_all(g);
                if (v.errand)
                {
                    TC_LOG_INFO("playerbot.v2", "[guide_errand] {} trains riding at npc {}", s.name(), v.npc);
                    Guide::ErrandWait(guid, 20);   // a try; looked at again in 20 s (learned -> on to the mount)
                }
                else GuideMark(guid, v);
            });
        case GuideAct::GetFp:
            return AtTarget(s, ai, emit, v, "idle:guide_getfp", now_ms, [&](ObjectGuid g) { emit.discover_taxi_node(g); });
        case GuideAct::Buy:
            // Scoon 2026-12-13: a vendor run whose vendor proved unreachable (the walk's no-progress skip): another vendor.
            if (v.vendor_errand && GuideDestSkipped(guid, v.x, v.y, now_ms))
            {
                TC_LOG_INFO("playerbot.v2", "[guide_vendor] {} vendor {} unreachable: trying another", s.name(), v.npc);
                Guide::VendorErrandFailed(guid, v.x, v.y);
                return false;
            }
            return AtTarget(s, ai, emit, v, "idle:guide_buy", now_ms, [&](ObjectGuid g)
            {
                if (v.vendor_errand)
                {
                    emit.vendor_sell_trash(g);
                    if (s.lowest_equipped_durability_pct() < 100) emit.repair_all(g);
                    TC_LOG_INFO("playerbot.v2", "[guide_vendor] {} vendor run at {}: sold greys, repaired; back to the guide", s.name(), v.npc);
                    Guide::VendorErrandDone(guid);
                    return;
                }
                if (v.item && v.count) emit.vendor_buy_by_entry(g, v.item, v.count);
                if (v.errand)
                {
                    TC_LOG_INFO("playerbot.v2", "[guide_errand] {} buys mount item {} at npc {}", s.name(), v.item, v.npc);
                    Guide::ErrandWait(guid, 20);   // the bought item is learned in the bags (SelfTick), then the errand is over
                }
            });
        case GuideAct::SetHome:
            return AtTarget(s, ai, emit, v, "idle:guide_sethome", now_ms, [&](ObjectGuid g)
            {
                emit.bind_homebind(g);
                ai.set_last_homebind_innkeeper(g);
                ai.set_hearth_zone(s.zone_id());
                GuideMark(guid, v);
            });
        case GuideAct::Fly:
        {
            NearbyUnit const* fm = s.nearest_npc_with_flag(UNIT_NPC_FLAG_FLIGHTMASTER);
            if (!fm || Dist2d(s, fm->x, fm->y) > 60.f)
            {
                // No flight master here: the next goal walks (or rides the travel graph) instead.
                GuideMark(guid, v);
                return false;
            }
            if (Dist2d(s, fm->x, fm->y) > kUseRange)
                return WalkTo(s, ai, emit, s.map_id(), fm->x, fm->y, fm->z, "idle:guide_fly", now_ms);
            if (s.is_mounted()) emit.dismount();
            emit.fly_to_node(fm->guid, v.node);
            GuideMark(guid, v);
            ai.set_last_rule_fired("idle:guide_fly");
            return true;
        }
        case GuideAct::Abandon:
            emit.abandon_quest(v.quest);
            ai.set_last_rule_fired("idle:guide_abandon");
            return true;
        case GuideAct::Goto:
            if (!v.has_pos) return false;
            // Scoon 2026-12-01 (overnight check 1): a goto spot the bot can't reach (Polestar point off the mesh, up a cliff) is a waypoint,
            // not a task: skip the goal at once (it walked at the cliff for the 12 minute goto timeout).
            if (v.map == s.map_id() && GuideDestSkipped(s.guid().GetCounter(), v.x, v.y, now_ms))
            {
                TC_LOG_INFO("playerbot.v2", "[guide_step] {} idle:guide_goto step={} goal={}: spot unreachable, goal skipped", s.name(),
                            v.step, uint32(v.goal));
                GuideMark(s.guid().GetCounter(), v);
                return true;
            }
            return WalkTo(s, ai, emit, v.map, v.x, v.y, v.z, "idle:guide_goto", now_ms);
        case GuideAct::Work:
        {
            // Scoon 2026-12-01: the guide does the work itself, step by step, instead of handing the spot to the native questing (which
            // attacked anything in reach and walked to quest-map points on cliffs):
            //  1. a quest target in reach (a mob of an unfinished kill objective, or one that drops an item the log still needs):
            //     attack it. Nothing else is attacked; a mob that attacks the bot is fought by the combat state as always.
            //  2. a quest object in reach (a node to loot / use): the native quest_use_go rules take it.
            //  3. otherwise patrol the goal's hotspots (Polestar's spots, snapped onto real spawns): walk to the nearest one, and
            //     from there on to the next, so the bot sweeps the camp the way a player does.
            // Corpses waiting to be looted first: idle:loot_drain (priority 222) takes them (it starved while this act always fired).
            if (Services::Registry().peek_loot_size(s.bot_id()) > 0) return false;
            float bx, by, bz; s.position(bx, by, bz);
            uint32 const now = s.published_at_ms();
            // A quest item the character can make (cooking / first aid recipes, the reagents in its bags): at the spell focus it
            // needs (a fire for cooking) if any, cast the recipe. Every 4 s (the cast takes a moment). No fire in sight: on to the
            // rest of the step (the goal skips after a minute of nothing).
            if (v.craft_spell)
            {
                static std::mutex craft_mx;
                static std::unordered_map<uint64, uint32> last_craft;
                NearbyObject const* fire = nullptr;
                float fd = 40.f * 40.f;
                if (v.craft_focus)
                    for (auto const& o : s.raw().world_objects.nearby_objects)
                    {
                        if (o.go_type != 8 /*GAMEOBJECT_TYPE_SPELL_FOCUS*/) continue;
                        GameObjectTemplate const* gt = sObjectMgr->GetGameObjectTemplate(o.entry);
                        if (!gt || (gt->spellFocus.spellFocusType != v.craft_focus && gt->spellFocus.spellFocusType2 != v.craft_focus)) continue;
                        float const d = (o.x - bx) * (o.x - bx) + (o.y - by) * (o.y - by);
                        if (d < fd) { fd = d; fire = &o; }
                    }
                if (!v.craft_focus || fire)
                {
                    if (fire && fd > 3.f * 3.f)
                    {
                        GuideWorkLog(s, v, "craft_walk", fire->entry, std::sqrt(fd), now);
                        return WalkTo(s, ai, emit, s.map_id(), fire->x, fire->y, fire->z, "idle:guide_work_craft", now);
                    }
                    bool due = false;
                    {
                        std::lock_guard<std::mutex> lk(craft_mx);
                        uint32& t = last_craft[s.guid().GetCounter()];
                        if (!t || now - t >= 4000u) { due = true; t = now | 1u; }
                    }
                    if (due)
                    {
                        emit.cast(v.craft_spell);
                        GuideWorkLog(s, v, "craft", v.craft_spell, fire ? std::sqrt(fd) : 0.f, now);
                    }
                    ai.set_last_rule_fired("idle:guide_work_craft");
                    return true;
                }
                GuideWorkLog(s, v, "craft_no_fire", v.craft_focus, 0.f, now);
            }
            // Polestar "use" goals: use the goal's item on its npc (alive or dead: corpses count, e.g. "use the rod on a slain
            // wolf"), or at the spot when the goal names no npc. The guide marks a quest-less use goal done once the item went off;
            // a quest's use goal is done when the objective credits.
            if (v.use_goal && v.item && s.has_item(v.item))
            {
                static std::mutex use_mx;
                static std::unordered_map<uint64, uint32> last_use;   // bot -> ms of the last use (the cast takes a moment)
                auto use_due = [&]() {
                    std::lock_guard<std::mutex> lk(use_mx);
                    uint32& t = last_use[s.guid().GetCounter()];
                    if (t && now - t < 4000u) return false;
                    t = now | 1u;
                    return true;
                };
                if (v.npc)
                {
                    NearbyUnit const* tgt = nullptr;
                    float td = 45.f * 45.f;
                    auto scan = [&](std::vector<NearbyUnit> const& list) {
                        for (auto const& u : list)
                        {
                            if (u.entry != v.npc) continue;
                            if (GuideDestSkipped(s.guid().GetCounter(), u.x, u.y, now)) continue;
                            float const d = (u.x - bx) * (u.x - bx) + (u.y - by) * (u.y - by);
                            if (d < td) { td = d; tgt = &u; }
                        }
                    };
                    scan(s.raw().combat.nearby_friends);
                    scan(s.raw().combat.nearby_enemies);
                    if (tgt)
                    {
                        if (td > kUseRange * kUseRange)
                        {
                            GuideWorkLog(s, v, "use_walk", v.npc, std::sqrt(td), now);
                            return WalkTo(s, ai, emit, s.map_id(), tgt->x, tgt->y, tgt->z, "idle:guide_work_use", now);
                        }
                        if (use_due())
                        {
                            emit.face_target(tgt->guid);
                            emit.use_item_by_entry(v.item, tgt->guid);
                            GuideWorkLog(s, v, "use_on", v.npc, std::sqrt(td), now);
                            if (!v.quest) GuideMark(s.guid().GetCounter(), v);
                        }
                        ai.set_last_rule_fired("idle:guide_work_use");
                        return true;
                    }
                    // npc not in sight: fall through (hotspots / camps / map point lead to it)
                }
                else if (v.has_pos && v.map == s.map_id())
                {
                    float const d = Dist2d(s, v.x, v.y);
                    if (d > 5.f)
                    {
                        GuideWorkLog(s, v, "use_walk", 0, d, now);
                        return WalkTo(s, ai, emit, v.map, v.x, v.y, v.z, "idle:guide_work_use", now);
                    }
                    if (use_due())
                    {
                        emit.use_item_by_entry(v.item);
                        GuideWorkLog(s, v, "use_here", v.item, d, now);
                        if (!v.quest) GuideMark(s.guid().GetCounter(), v);
                    }
                    ai.set_last_rule_fired("idle:guide_work_use");
                    return true;
                }
            }
            NearbyUnit const* target = nullptr;
            float target_d = 45.f * 45.f;
            ObjectGuid const recent = ai.last_engage_target();
            bool const recent_active = !recent.IsEmpty() && now - ai.last_engage_at_ms() < 8000u;
            for (auto const& u : s.raw().combat.nearby_enemies)
            {
                if (!u.guid.IsCreature() || u.hp <= 0 || u.untargetable || u.is_pacified) continue;
                if (u.victim != ObjectGuid::Empty && u.victim != s.guid()) continue;   // someone else's fight
                if (u.level > s.level() + 3u) continue;   // Scoon 2026-12-13: as FindQuestMobs
                if (recent_active && u.guid == recent) continue;   // the engage that was just refused
                if (!Guide::IsQuestTargetMob(s.raw(), u.entry)) continue;
                if (GuideDestSkipped(s.guid().GetCounter(), u.x, u.y, now)) continue;   // its spot proved unreachable
                if (Guide::EngageBlacklisted(s.guid().GetCounter(), u.guid)) continue;   // Scoon 2026-12-13: no path / never came
                float const d = (u.x - bx) * (u.x - bx) + (u.y - by) * (u.y - by);
                if (d < target_d) { target_d = d; target = &u; }
            }
            // Scoon 2026-12-13: the 200 y pick (FindQuestMobs) avoids packs and wins when it has a mob; none on low HP / mana.
            if (target && (!v.qt_guid.IsEmpty() || (v.rest_first && !s.in_combat()))) target = nullptr;
            if (target)
            {
                // Scoon 2026-12-13: into the class's pull reach first (see GuidePullReach).
                float const td = std::sqrt(target_d);
                if (td > GuidePullReach(s))
                {
                    GuideWorkLog(s, v, "near_walk", target->entry, td, now);
                    return WalkTo(s, ai, emit, s.map_id(), target->x, target->y, target->z, "idle:guide_work_mob", now);
                }
                if (!emit.start_attack(target->guid)) return true;
                ai.note_engage(target->guid, now);
                ai.set_last_rule_fired("idle:guide_work_kill");
                return true;
            }
            // Scoon 2026-12-13: a quest mob further out (the enemy list above only reaches 40 y): the 200 y scan of the world
            // (Guide::FindQuestMobs). Walk to it; in reach, attack it. And the 3 minute rule: a goal that needs kills or drops, with no
            // quest mob seen for 3 minutes (the mob is not there, not attackable, or the quest is broken), is skipped.
            {
                struct Seen { uint32 gen = 0; uint16 step = 0; uint8 goal = 0; uint32 last = 0; };
                static std::mutex seen_mx;
                static std::unordered_map<uint64, Seen> seen;
                bool give_up = false;
                if (v.qt_wanted)
                {
                    std::lock_guard<std::mutex> lk(seen_mx);
                    Seen& sn = seen[s.guid().GetCounter()];
                    DeathPause(s.guid().GetCounter(), sn.last, now);   // Scoon 2026-12-13: a corpse run is not "no quest mob seen"
                    if (sn.gen != v.gen || sn.step != v.step || sn.goal != v.goal || !sn.last)
                        sn = Seen{ v.gen, v.step, v.goal, now | 1u };
                    if (!v.qt_guid.IsEmpty() || !v.qo_guid.IsEmpty() || v.rest_first) sn.last = now | 1u;
                    else if (now - sn.last > 180000u) { give_up = true; sn.last = now | 1u; }
                }
                if (give_up)
                {
                    TC_LOG_INFO("playerbot.v2", "[guide_stuck] {} quest={}: no quest mob or object seen for 3 min (200 y scan and spawn points), goal skipped",
                                s.name(), v.quest);
                    GuideMark(s.guid().GetCounter(), v);
                    return true;
                }
            }
            // Scoon 2026-12-13: low HP / mana and out of combat: stand still and let the eat / drink / bandage rules run.
            if (v.rest_first && !s.in_combat())
            {
                GuideWorkLog(s, v, "rest_first", 0, 0.f, now);
                return false;
            }
            if (!v.qt_guid.IsEmpty() && !GuideDestSkipped(s.guid().GetCounter(), v.qt_x, v.qt_y, now))
            {
                float const d = std::sqrt((v.qt_x - bx) * (v.qt_x - bx) + (v.qt_y - by) * (v.qt_y - by));
                // Scoon 2026-12-13: walk into the class's pull reach first. A melee bot "attacked" from 28 y and stood there: the attack
                // only names the victim, nothing walked it in, and the mob never noticed it.
                Guide::NoteEngageSteer(s.guid().GetCounter());
                if (d <= GuidePullReach(s))
                {
                    if (!emit.start_attack(v.qt_guid)) return true;
                    ai.note_engage(v.qt_guid, now);
                    GuideWorkLog(s, v, "mob_attack", v.qt_entry, d, now);
                    ai.set_last_rule_fired("idle:guide_work_kill");
                    return true;
                }
                GuideWorkLog(s, v, "mob_walk", v.qt_entry, d, now);
                return WalkTo(s, ai, emit, s.map_id(), v.qt_x, v.qt_y, v.qt_z, "idle:guide_work_mob", now);
            }
            // A quest object (box, chest, node) in sight: walk to it ourselves (the native walkers are off while the guide steers),
            // and leave the last few yards to the native in-range use / loot rules. One the bot has stood at for 15 s without
            // getting it (looted by someone, not usable) is skipped for 3 minutes.
            {
                NearbyObject const* obj = nullptr;
                float obj_d = 60.f * 60.f;
                for (auto const& o : s.raw().world_objects.nearby_objects)
                {
                    float const d = (o.x - bx) * (o.x - bx) + (o.y - by) * (o.y - by);
                    if (d >= obj_d || !Guide::IsQuestTargetObject(s.raw(), o.entry)) continue;
                    if (GuideObjectSkipped(s.guid().GetCounter(), o.guid.GetCounter(), now)) continue;
                    if (GuideDestSkipped(s.guid().GetCounter(), o.x, o.y, now)) continue;
                    if (Guide::EngageBlacklisted(s.guid().GetCounter(), o.guid)) continue;   // Scoon 2026-12-13: no path / not usable
                    if (!v.qo_guid.IsEmpty() && o.guid == v.qo_guid) { obj_d = d; obj = &o; break; }   // the committed one first
                    obj_d = d; obj = &o;
                }
                if (obj)
                {
                    if (obj->guid == v.qo_guid) Guide::NoteEngageSteer(s.guid().GetCounter());
                    if (obj_d > 4.f * 4.f)
                    {
                        GuideWorkLog(s, v, "object", obj->entry, std::sqrt(obj_d), now);
                        return WalkTo(s, ai, emit, s.map_id(), obj->x, obj->y, obj->z, "idle:guide_work_object", now);
                    }
                    GuideObjectNear(s.guid().GetCounter(), obj->guid.GetCounter(), now);
                    // In reach: open / use it (the native quest cascade is off while the guide steers).
                    emit.face_target(obj->guid);
                    emit.use_game_object(obj->guid);
                    GuideWorkLog(s, v, "use_object", obj->entry, std::sqrt(obj_d), now);
                    ai.set_last_rule_fired("idle:guide_work_object");
                    return true;
                }
            }
            // Scoon 2026-12-13: a quest object further out than the snapshot sees (the 200 y scan): walk to it; in reach, use it.
            if (!v.qo_guid.IsEmpty() && !GuideObjectSkipped(s.guid().GetCounter(), v.qo_guid.GetCounter(), now)
                && !GuideDestSkipped(s.guid().GetCounter(), v.qo_x, v.qo_y, now))
            {
                float const d = std::sqrt((v.qo_x - bx) * (v.qo_x - bx) + (v.qo_y - by) * (v.qo_y - by));
                Guide::NoteEngageSteer(s.guid().GetCounter());
                if (d > 4.f)
                {
                    GuideWorkLog(s, v, "object_far", v.qo_entry, d, now);
                    return WalkTo(s, ai, emit, s.map_id(), v.qo_x, v.qo_y, v.qo_z, "idle:guide_work_object", now);
                }
                GuideObjectNear(s.guid().GetCounter(), v.qo_guid.GetCounter(), now);
                emit.face_target(v.qo_guid);
                emit.use_game_object(v.qo_guid);
                GuideWorkLog(s, v, "use_object", v.qo_entry, d, now);
                ai.set_last_rule_fired("idle:guide_work_object");
                return true;
            }
            // Talk-to objectives (QUEST_OBJECTIVE_TALKTO = 3) of the guide's quest: walk to the npc and talk to it (gossip).
            for (auto const& q : s.raw().quest_log.quests)
            {
                if (q.quest_id != v.quest) continue;
                for (auto const& ob : q.objectives)
                {
                    if (ob.type != 3 || ob.progress >= ob.amount || ob.object_id <= 0) continue;
                    Found const f = FindNpc(s, uint32(ob.object_id));
                    if (!f.ok) continue;
                    float const d = Dist2d(s, f.x, f.y);
                    if (d > kUseRange)
                    {
                        GuideWorkLog(s, v, "talk_walk", uint32(ob.object_id), d, now);
                        return WalkTo(s, ai, emit, s.map_id(), f.x, f.y, f.z, "idle:guide_work_talk", now);
                    }
                    emit.face_target(f.guid);
                    emit.interact_with_npc(f.guid);
                    GuideWorkLog(s, v, "talk", uint32(ob.object_id), d, now);
                    ai.set_last_rule_fired("idle:guide_work_talk");
                    return true;
                }
            }
            // Scoon 2026-12-13: no quest mob in 200 y: the nearest spawn point of one (the creature table: where Questie would pin it),
            // ahead of the guide's own map points. Reached with nothing there: marked searched for 3 minutes, the next one is taken.
            if (v.qs_set && !GuideDestSkipped(s.guid().GetCounter(), v.qs_x, v.qs_y, now))
            {
                float const d = std::sqrt((v.qs_x - bx) * (v.qs_x - bx) + (v.qs_y - by) * (v.qs_y - by));
                if (d <= 12.f)
                {
                    // Scoon 2026-12-13: at the spawn point, look for 8 s (a respawn, an object popping in, the 200 y scan catching
                    // up), then mark it searched and go on to the next one.
                    static std::mutex at_mx;
                    static std::unordered_map<uint64, std::pair<std::array<float, 2>, uint32>> at;
                    bool done = false;
                    {
                        std::lock_guard<std::mutex> lk(at_mx);
                        auto& a = at[s.guid().GetCounter()];
                        if (std::fabs(a.first[0] - v.qs_x) > 1.f || std::fabs(a.first[1] - v.qs_y) > 1.f || !a.second)
                            a = { std::array<float, 2>{ v.qs_x, v.qs_y }, now | 1u };
                        else if (now - a.second > 8000u) { done = true; a.second = 0; }
                    }
                    if (done)
                    {
                        Guide::QuestSpawnSearched(s.guid().GetCounter(), bx, by);   // 100 y round where it stands: next search elsewhere
                        GuideWorkLog(s, v, "spawn_empty", v.qs_entry, d, now);
                    }
                    else GuideWorkLog(s, v, "spawn_look", v.qs_entry, d, now);
                    return true;
                }
                GuideWorkLog(s, v, "spawn_walk", v.qs_entry, d, now);
                return WalkTo(s, ai, emit, s.map_id(), v.qs_x, v.qs_y, v.qs_z, "idle:guide_work_spawn", now);
            }
            // Patrol the hotspots.
            // Scoon 2026-12-02: a patrol cursor per bot. Before, each tick walked to "the spot after the nearest one"; with two spots
            // close together the nearest flipped as it walked and it ran back and forth between them (quest 315 at Shimmer Ridge,
            // spots 7 and 8, for half an hour). Now it keeps the spot it is walking to, moves on once within 8 y of it (or after
            // 90 s of not getting there), and goes round the loop in order.
            if (!v.spots.empty())
            {
                struct Cursor { uint32 gen = 0; uint16 step = 0; uint8 goal = 0; size_t idx = 0; uint32 since = 0; bool set = false; };
                static std::mutex cur_mx;
                static std::unordered_map<uint64, Cursor> cursors;
                size_t const n = v.spots.size();
                auto dsq = [&](size_t i) { return (v.spots[i][0] - bx) * (v.spots[i][0] - bx) + (v.spots[i][1] - by) * (v.spots[i][1] - by); };
                size_t pick = 0;
                bool arrived_single = false;
                float to_d = 0.f;
                {
                    std::lock_guard<std::mutex> lk(cur_mx);
                    Cursor& cu = cursors[s.guid().GetCounter()];
                    if (!cu.set || cu.gen != v.gen || cu.step != v.step || cu.goal != v.goal || cu.idx >= n)
                    {
                        size_t near_i = 0;
                        for (size_t i = 1; i < n; ++i) if (dsq(i) < dsq(near_i)) near_i = i;
                        cu = Cursor{ v.gen, v.step, v.goal, near_i, now | 1u, true };
                    }
                    bool const arrived = dsq(cu.idx) <= 8.f * 8.f;
                    if (n == 1) arrived_single = arrived;
                    else if (arrived || now - cu.since > 90000u)
                    {
                        cu.idx = (cu.idx + 1) % n;
                        cu.since = now | 1u;
                    }
                    // Skip spots that proved unreachable (the next one round the loop).
                    for (size_t k = 0; k < n && GuideDestSkipped(s.guid().GetCounter(), v.spots[cu.idx][0], v.spots[cu.idx][1], now); ++k)
                    {
                        cu.idx = (cu.idx + 1) % n;
                        cu.since = now | 1u;
                    }
                    pick = cu.idx;
                    to_d = std::sqrt(dsq(pick));
                }
                if (arrived_single)
                {
                    GuideWorkLog(s, v, "wait_at_spot", 0, to_d, now);
                    return true;   // one spot, reached: wait for a respawn
                }
                auto const& sp = v.spots[pick];
                GuideWorkLog(s, v, "patrol", uint32(pick), to_d, now);
                return WalkTo(s, ai, emit, s.map_id(), sp[0], sp[1], sp[2] != 0.f ? sp[2] : bz, "idle:guide_work_patrol", now);
            }
            // No hotspots (collect / use goals): the spawn clusters of the quest's unfinished objectives (built from the world DB at
            // start: creature / object spawns, quest item droppers), nearest first. Before, the bot walked to Polestar's single map
            // point and, nothing there, the native walkers pulled it away and the guide pulled it back (back and forth).
            if (v.quest)
            {
                ObjectiveCluster best{};
                bool have = false;
                float best_d = std::numeric_limits<float>::max();
                for (auto const& q : s.raw().quest_log.quests)
                {
                    if (q.quest_id != v.quest) continue;
                    for (auto const& ob : q.objectives)
                    {
                        if (ob.progress >= ob.amount) continue;
                        ObjectiveCluster cl;
                        if (!PickQuestObjectiveCluster(v.quest, ob.id, s.map_id(), bx, by, cl) || cl.map_id != s.map_id()) continue;
                        if (GuideDestSkipped(s.guid().GetCounter(), cl.x, cl.y, now)) continue;
                        float const d = (cl.x - bx) * (cl.x - bx) + (cl.y - by) * (cl.y - by);
                        if (d < best_d) { best_d = d; best = cl; have = true; }
                    }
                }
                if (have)
                {
                    float const reach = std::max(15.f, std::min(best.radius, 40.f));
                    if (best_d > reach * reach)
                    {
                        GuideWorkLog(s, v, "cluster", best.anchor_entry, std::sqrt(best_d), now);
                        return WalkTo(s, ai, emit, best.map_id, best.x, best.y, best.z, "idle:guide_work_travel", now);
                    }
                    // Scoon 2026-12-02: at most 2 minutes at a camp with nothing to fight (a mob it can't attack, e.g. Forever quest
                    // 98326's 271587 stood there 6 min): the camp is skipped for 3 min and the next one / the goal timeout follows.
                    {
                        struct CampWait { float x = 0, y = 0; uint32 since = 0; };
                        static std::mutex cw_mx;
                        static std::unordered_map<uint64, CampWait> cws;
                        bool give_up = false;
                        {
                            std::lock_guard<std::mutex> lk(cw_mx);
                            CampWait& w = cws[s.guid().GetCounter()];
                            if (!w.since || std::fabs(w.x - best.x) > 1.f || std::fabs(w.y - best.y) > 1.f || now - w.since > 300000u)
                                w = CampWait{ best.x, best.y, now | 1u };
                            else if (now - w.since > 120000u) { give_up = true; w.since = 0; }
                        }
                        if (give_up)
                        {
                            GuideDestSkip(s.guid().GetCounter(), best.x, best.y, now);
                            TC_LOG_INFO("playerbot.v2", "[guide_stuck] {} quest={} camp of entry {}: nothing to fight for 2 min, skipped for 3 min",
                                        s.name(), v.quest, best.anchor_entry);
                            return false;
                        }
                    }
                    GuideWorkLog(s, v, "wait_at_cluster", best.anchor_entry, std::sqrt(best_d), now);
                    return true;   // at the camp, nothing up: wait here for a respawn (no native walker drags it off)
                }
            }
            if (v.has_pos)
            {
                if (v.map != s.map_id() || Dist2d(s, v.x, v.y) > 20.f)
                {
                    GuideWorkLog(s, v, "map_point", 0, Dist2d(s, v.x, v.y), now);
                    return WalkTo(s, ai, emit, v.map, v.x, v.y, v.z, "idle:guide_work_travel", now);
                }
                GuideWorkLog(s, v, "wait_at_point", 0, 0.f, now);
                // Nothing the guide knows how to do here (no hotspot, no spawn camp, no quest mob / object / npc in sight): an objective
                // it can't do (learn a skill, a scripted event). Give it 3 minutes, then skip the goal (was the 35 minute goal timeout).
                {
                    static std::mutex mx;
                    static std::unordered_map<uint64, std::pair<uint64, uint32>> since;
                    uint64 const key = (uint64(v.gen) << 24) ^ (uint64(v.step) << 8) ^ uint64(v.goal);
                    bool give_up = false;
                    {
                        std::lock_guard<std::mutex> lk(mx);
                        auto& e = since[s.guid().GetCounter()];
                        DeathPause(s.guid().GetCounter(), e.second, now);   // Scoon 2026-12-13
                        if (e.first != key || !e.second) e = { key, now | 1u };
                        else if (now - e.second > 180000u) { give_up = true; e = { 0, 0 }; }
                    }
                    if (give_up)
                    {
                        TC_LOG_INFO("playerbot.v2", "[guide_step] {} quest={} step={} goal={}: nothing to do at the spot for 3 min, goal skipped",
                                    s.name(), v.quest, v.step, uint32(v.goal));
                        GuideMark(s.guid().GetCounter(), v);
                    }
                }
                return true;   // at the goal's map point: wait for a respawn
            }
            GuideWorkLog(s, v, "nothing", 0, 0.f, now);
            // Nothing the guide can do for this goal (a crafted item without its materials, a scripted objective): skip it after a
            // minute (it was the 6 / 35 minute goal timeout, standing still - the native rules are off while the guide steers).
            {
                static std::mutex mx;
                static std::unordered_map<uint64, std::pair<uint64, uint32>> since;
                uint64 const key = (uint64(v.gen) << 24) ^ (uint64(v.step) << 8) ^ uint64(v.goal);
                bool give_up = false;
                {
                    std::lock_guard<std::mutex> lk(mx);
                    auto& e = since[s.guid().GetCounter()];
                    DeathPause(s.guid().GetCounter(), e.second, now);   // Scoon 2026-12-13
                    if (e.first != key || !e.second) e = { key, now | 1u };
                    else if (now - e.second > 60000u) { give_up = true; e = { 0, 0 }; }
                }
                if (give_up)
                {
                    TC_LOG_INFO("playerbot.v2", "[guide_step] {} quest={} step={} goal={}: nothing the guide can do for 60 s, goal skipped",
                                s.name(), v.quest, v.step, uint32(v.goal));
                    GuideMark(s.guid().GetCounter(), v);
                }
            }
            return true;
        }
        default:
            return false;
    }
}

} // namespace

void RegisterGuideRules(IdleRuleRegistry& r)
{
    IdleRule rule;
    rule.name = "idle:guide_follow";
    rule.priority = 699;
    rule.gate = &GuideFollowGate;
    rule.fire = &GuideFollowFire;
    rule.min_interval_ms = 700;
    r.register_rule(std::move(rule));
}

} // namespace Playerbot
