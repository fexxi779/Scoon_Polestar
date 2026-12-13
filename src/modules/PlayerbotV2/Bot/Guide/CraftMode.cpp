// CraftMode - profession levelling for the self-bot (Scoon's Polestar patch, 2026-12-02). See CraftMode.h.
#include "Bot/Guide/CraftMode.h"
#include "Bot/Guide/ProfessionRoutes.h"

#include "Cell.h"
#include "CellImpl.h"
#include "Chat.h"
#include "Creature.h"
#include "CreatureData.h"
#include "DB2Stores.h"
#include "GameObject.h"
#include "GameTime.h"
#include "GridNotifiers.h"
#include "GridNotifiersImpl.h"
#include "ItemTemplate.h"
#include "Log.h"
#include "MotionMaster.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "SpellHistory.h"
#include "StringFormat.h"
#include "Trainer.h"
#include "WorldSession.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <mutex>
#include <unordered_map>

namespace Playerbot::Craft {

namespace {

struct State
{
    uint16 skill = 0;
    bool active = false;
    bool busy = false;
    uint32 next_ms = 0;
    std::string blocker;                    // why it is not crafting right now
    std::map<uint32, uint32> need;          // farm list: item -> how many more
    uint32 note_ms = 0;                     // last "need ..." line to the player
    uint32 crafted = 0;
    uint32 walk_since_ms = 0;               // walking to a station / vendor since
    uint32 station_cooldown_ms = 0;         // a station proved unreachable: none tried until then
};

std::mutex g_mx;
std::unordered_map<uint64, State> g_state;
std::unordered_map<uint64, uint32> g_byname;   // (skill << 32 | name hash) -> spell, cache

std::string Lower(std::string s)
{
    for (char& c : s) c = char(std::tolower(uint8(c)));
    return s;
}

char const* ProfName(uint16 skill)
{
    for (ProfessionName const& n : kProfessions) if (n.skill == skill) return n.name;
    return "?";
}

std::string ItemName(uint32 entry)
{
    if (ItemTemplate const* t = sObjectMgr->GetItemTemplate(entry)) return t->GetName(DEFAULT_LOCALE);
    return Trinity::StringFormat("item {}", entry);
}

// A recipe given by name only (spell 0 in the route): the spell of that name among the skill's SkillLineAbility entries.
uint32 ResolveRecipe(RouteStep const& st)
{
    if (st.spell) return st.spell;
    uint64 const key = (uint64(st.skill) << 32) | uint32(std::hash<std::string>{}(st.recipe));
    {
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_byname.find(key);
        if (it != g_byname.end()) return it->second;
    }
    uint32 found = 0;
    std::string const want = Lower(st.recipe);
    for (SkillLineAbilityEntry const* sla : sSkillLineAbilityStore)
    {
        if (!sla || sla->SkillLine != st.skill || sla->Spell <= 0) continue;
        SpellInfo const* si = sSpellMgr->GetSpellInfo(uint32(sla->Spell), DIFFICULTY_NONE);
        if (si && si->SpellName && Lower((*si->SpellName)[DEFAULT_LOCALE]) == want) { found = uint32(sla->Spell); break; }
    }
    std::lock_guard<std::mutex> lk(g_mx);
    g_byname[key] = found;
    return found;
}

RouteStep const* CurrentStep(uint16 skill, uint32 value)
{
    RouteStep const* first = nullptr;
    for (RouteStep const& st : kRoutes)
    {
        if (st.skill != skill) continue;
        if (!first) first = &st;
        if (value >= st.from && value < st.to) return &st;
    }
    if (first && value < first->from) return first;
    return nullptr;   // past the route's end
}

template <typename F>
void ForCreaturesNear(Player* p, float range, F&& f)
{
    std::list<Creature*> near;
    Trinity::AnyUnitInObjectRangeCheck check(p, range);
    Trinity::CreatureListSearcher<Trinity::AnyUnitInObjectRangeCheck> searcher(p, near, check);
    Cell::VisitGridObjects(p, searcher, range);
    for (Creature* c : near)
        if (c && c->IsAlive())
            f(c);
}

// Does this trainer spell raise the cap of / teach `skill` (a profession rank)?
bool RaisesSkill(uint32 spell_id, uint16 skill)
{
    auto steps = [&](SpellInfo const* si)
    {
        if (!si) return false;
        for (SpellEffectInfo const& e : si->GetEffects())
            if ((e.Effect == SPELL_EFFECT_SKILL_STEP || e.Effect == SPELL_EFFECT_SKILL) && uint32(e.MiscValue) == skill) return true;
        return false;
    };
    SpellInfo const* si = sSpellMgr->GetSpellInfo(spell_id, DIFFICULTY_NONE);
    if (steps(si)) return true;
    if (si)
        for (SpellEffectInfo const& e : si->GetEffects())
            if (e.Effect == SPELL_EFFECT_LEARN_SPELL && steps(sSpellMgr->GetSpellInfo(e.TriggerSpell, DIFFICULTY_NONE))) return true;
    return false;
}

// A profession trainer within 25 y teaches `spell_id` (a recipe), or the next rank of `skill` when spell_id is 0. True if taught.
bool TrainNearby(Player* p, uint16 skill, uint32 spell_id)
{
    bool taught = false;
    ForCreaturesNear(p, 25.0f, [&](Creature* npc)
    {
        if (taught) return;
        Trainer::Trainer const* tr = sObjectMgr->GetTrainer(sObjectMgr->GetCreatureDefaultTrainer(npc->GetEntry()));
        if (!tr || tr->GetType() != Trainer::Type::Tradeskill) return;
        for (Trainer::Spell const& ts : tr->GetSpells())
        {
            if (p->HasSpell(ts.SpellId)) continue;
            if (spell_id ? ts.SpellId != spell_id : !RaisesSkill(ts.SpellId, skill)) continue;
            if (ts.MoneyCost > p->GetMoney() || ts.ReqLevel > p->GetLevel()) continue;
            if (ts.ReqSkillLine && (!p->HasSkill(ts.ReqSkillLine) || p->GetSkillValue(ts.ReqSkillLine) < ts.ReqSkillRank)) continue;
            tr->TeachSpell(npc, p, ts.SpellId);
            if (p->HasSpell(ts.SpellId) || !spell_id)
            {
                taught = true;
                TC_LOG_INFO("playerbot.v2", "[craft] {} learns {} from {}", p->GetName(), ts.SpellId, npc->GetName());
                ChatHandler(p->GetSession()).SendSysMessage(Trinity::StringFormat("Craft: learned {} from {}.",
                    spell_id ? "a recipe" : "the next rank", npc->GetName()));
            }
            return;
        }
    });
    return taught;
}

// A vendor within 25 y that sells `item`: its guid, list slot and position.
struct VendorHit { Creature* npc = nullptr; uint32 slot = 0; };
VendorHit VendorSelling(Player* p, uint32 item)
{
    VendorHit best;
    float bd = 0.f;
    ForCreaturesNear(p, 25.0f, [&](Creature* npc)
    {
        VendorItemData const* items = sObjectMgr->GetNpcVendorItemList(npc->GetEntry());
        if (!items) return;
        for (uint32 i = 0; i < items->m_items.size(); ++i)
            if (items->m_items[i].item == item && !items->m_items[i].ExtendedCost)
            {
                float const d = p->GetExactDist2d(npc);
                if (!best.npc || d < bd) { best.npc = npc; best.slot = i; bd = d; }
                return;
            }
    });
    return best;
}

GameObject* StationNear(Player* p, uint32 focus, float range)
{
    struct Check
    {
        Player* p; uint32 focus; float range;
        bool operator()(GameObject* go) const
        {
            if (!go->isSpawned() || go->GetGoType() != GAMEOBJECT_TYPE_SPELL_FOCUS) return false;
            GameObjectTemplate const* t = go->GetGOInfo();
            if (!t || (t->spellFocus.spellFocusType != focus && t->spellFocus.spellFocusType2 != focus)) return false;
            return p->IsWithinDistInMap(go, range);
        }
    } check{ p, focus, range };
    std::list<GameObject*> found;
    Trinity::GameObjectListSearcher<Check> searcher(p, found, check);
    Cell::VisitGridObjects(p, searcher, range);
    GameObject* best = nullptr;
    for (GameObject* go : found)
        if (!best || p->GetExactDist2d(go) < p->GetExactDist2d(best)) best = go;
    return best;
}

void Walk(Player* p, WorldObject const* to, State& st, uint32 now)
{
    if (!st.walk_since_ms) st.walk_since_ms = now | 1u;
    p->GetMotionMaster()->MovePoint(0, to->GetPositionX(), to->GetPositionY(), to->GetPositionZ());
}

} // namespace

std::string Set(Player* p, std::string const& key_in)
{
    std::string const key = Lower(key_in);
    uint16 skill = 0;
    for (ProfessionName const& n : kProfessions)
        if (key == n.key || key == Lower(n.name)) { skill = n.skill; break; }
    if (!skill && !key.empty() && std::all_of(key.begin(), key.end(), ::isdigit)) skill = uint16(std::stoul(key));
    if (!skill || !CurrentStep(skill, 0))
        return "Craft: no route for that. Have: first aid, cooking, tailoring, leatherworking, blacksmithing, engineering, alchemy, enchanting.";
    std::lock_guard<std::mutex> lk(g_mx);
    State& st = g_state[p->GetGUID().GetCounter()];
    st = State{};
    st.skill = skill;
    st.active = true;
    return Trinity::StringFormat("Craft: levelling {} (skill {}/{}). It crafts when it has the materials and a station is near, and "
        "quests in between. `.playerbot self craft status` shows what it needs.", ProfName(skill),
        p->HasSkill(skill) ? p->GetSkillValue(skill) : 0, p->HasSkill(skill) ? p->GetMaxSkillValue(skill) : 0);
}

void Off(uint64 guid)
{
    std::lock_guard<std::mutex> lk(g_mx);
    g_state.erase(guid);
}

bool Busy(uint64 guid)
{
    std::lock_guard<std::mutex> lk(g_mx);
    auto it = g_state.find(guid);
    return it != g_state.end() && it->second.active && it->second.busy;
}

std::string Status(Player* p)
{
    std::lock_guard<std::mutex> lk(g_mx);
    auto it = g_state.find(p->GetGUID().GetCounter());
    if (it == g_state.end() || !it->second.active) return "Craft: off. `.playerbot self craft <profession>` to level one.";
    State const& st = it->second;
    uint32 const value = p->HasSkill(st.skill) ? p->GetSkillValue(st.skill) : 0;
    RouteStep const* step = CurrentStep(st.skill, value);
    std::string need;
    for (auto const& [item, n] : st.need)
        need += Trinity::StringFormat("{}{}x {}", need.empty() ? "" : ", ", n, ItemName(item));
    return Trinity::StringFormat("Craft: {} {}/{}{}. {} crafted this session.{}{}", ProfName(st.skill), value,
        p->HasSkill(st.skill) ? p->GetMaxSkillValue(st.skill) : 0,
        step ? Trinity::StringFormat(", step {} ({}-{})", step->recipe, step->from, step->to) : std::string(", route done"),
        st.crafted, st.blocker.empty() ? std::string() : " Now: " + st.blocker + ".",
        need.empty() ? std::string() : " Farm list: " + need + ".");
}

void Tick(Player* p)
{
    if (!p || !p->GetSession()) return;
    uint64 const guid = p->GetGUID().GetCounter();
    uint32 const now = GameTime::GetGameTimeMS();
    State st;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_state.find(guid);
        if (it == g_state.end() || !it->second.active) return;
        if (it->second.next_ms && int32(now - it->second.next_ms) < 0) return;
        st = it->second;
    }
    st.next_ms = (now + 1000u) | 1u;
    auto save = [&]() { std::lock_guard<std::mutex> lk(g_mx); auto it = g_state.find(guid); if (it != g_state.end()) it->second = st; };
    auto block = [&](std::string why, uint32 retry_ms = 5000u)
    {
        st.busy = false; st.blocker = std::move(why); st.walk_since_ms = 0; st.next_ms = (now + retry_ms) | 1u; save();
    };

    if (!p->IsAlive() || p->IsInCombat() || p->IsInFlight()) { st.busy = false; save(); return; }
    if (p->IsNonMeleeSpellCast(false)) { st.busy = true; save(); return; }   // a craft is being cast

    // Profession and rank.
    uint16 const skill = st.skill;
    if (!p->HasSkill(skill) || p->GetSkillValue(skill) >= p->GetMaxSkillValue(skill))
    {
        if (TrainNearby(p, skill, 0)) { st.busy = false; st.blocker.clear(); save(); return; }
        if (!p->HasSkill(skill)) return block(Trinity::StringFormat("learn {} at a trainer", ProfName(skill)), 15000u);
    }
    uint32 const value = p->GetSkillValue(skill);
    uint32 const cap = p->GetMaxSkillValue(skill);
    RouteStep const* step = CurrentStep(skill, value);
    if (!step || value >= 300)
    {
        ChatHandler(p->GetSession()).SendSysMessage(Trinity::StringFormat("Craft: {} route done ({}).", ProfName(skill), value));
        st.active = false; st.busy = false; save();
        return;
    }
    if (value >= cap)
        return block(Trinity::StringFormat("skill capped at {}: train the next {} rank at a trainer", cap, ProfName(skill)), 15000u);

    // Recipe.
    uint32 const spell = ResolveRecipe(*step);
    if (!spell) return block(Trinity::StringFormat("recipe {} not found in the spell data", step->recipe), 60000u);
    if (!p->HasSpell(spell) && !TrainNearby(p, skill, spell))
        return block(Trinity::StringFormat("learn the recipe {} (a trainer, or a pattern / recipe item)", step->recipe), 15000u);
    SpellInfo const* si = sSpellMgr->GetSpellInfo(spell, DIFFICULTY_NONE);
    if (!si) return block("recipe spell missing", 60000u);
    for (SpellEffectInfo const& e : si->GetEffects())
        if (e.Effect == SPELL_EFFECT_ENCHANT_ITEM || e.Effect == SPELL_EFFECT_ENCHANT_ITEM_TEMPORARY)
            return block(Trinity::StringFormat("{} enchants an item: not done by craft mode yet", step->recipe), 60000u);

    // Materials and tools: buy what a vendor in reach sells, the rest goes on the farm list.
    uint32 const span = std::max<uint32>(1, step->to - step->from);
    uint32 const left = std::max<uint32>(1, uint32(step->crafts) * (step->to - std::min<uint32>(value, step->to)) / span);
    std::map<uint32, uint32> need;
    bool walking = false;
    auto get = [&](uint32 item, uint32 per_craft, uint32 crafts) -> bool   // true when it has enough for one craft
    {
        uint32 const have = p->GetItemCount(item, false);
        uint32 const want = per_craft * crafts;
        if (have < want)
        {
            VendorHit v = VendorSelling(p, item);
            ItemTemplate const* t = sObjectMgr->GetItemTemplate(item);
            if (v.npc && t)
            {
                if (p->GetExactDist2d(v.npc) > 4.0f) { Walk(p, v.npc, st, now); walking = true; return false; }
                uint32 const buy_count = std::max<uint32>(1, t->GetBuyCount());
                uint32 const stack = std::max<uint32>(1, t->GetMaxStackSize());
                uint32 n = std::min<uint32>(want - have, stack);
                n = ((n + buy_count - 1) / buy_count) * buy_count;
                if (uint64(t->GetBuyPrice()) * (n / buy_count) <= p->GetMoney())
                    p->BuyItemFromVendorSlot(v.npc->GetGUID(), v.slot, item, n, NULL_BAG, NULL_SLOT);
            }
        }
        uint32 const now_have = p->GetItemCount(item, false);
        if (now_have < want) need[item] = want - now_have;
        return now_have >= per_craft;
    };
    bool can = true;
    for (size_t i = 0; i < si->Reagent.size(); ++i)
        if (si->Reagent[i] > 0 && si->ReagentCount[i] > 0)
            can = get(uint32(si->Reagent[i]), uint32(si->ReagentCount[i]), left) && can;
    for (size_t i = 0; i < si->Totem.size(); ++i)
        if (si->Totem[i] > 0)
            can = get(uint32(si->Totem[i]), 1, 1) && can;
    std::string tools;
    for (size_t i = 0; i < si->TotemCategory.size(); ++i)
        if (si->TotemCategory[i] && !p->HasItemTotemCategory(si->TotemCategory[i]))
        { can = false; tools += Trinity::StringFormat("{}tool category {}", tools.empty() ? "" : ", ", si->TotemCategory[i]); }
    st.need = need;
    if (walking) { st.busy = true; st.blocker = "walking to a vendor"; save(); return; }
    if (!can)
    {
        if (!need.empty() && (!st.note_ms || now - st.note_ms > 600000u))
        {
            st.note_ms = now | 1u;
            std::string list;
            for (auto const& [item, n] : need) list += Trinity::StringFormat("{}{}x {}", list.empty() ? "" : ", ", n, ItemName(item));
            ChatHandler(p->GetSession()).SendSysMessage(Trinity::StringFormat(
                "Craft ({} {}): need {} - questing on; it crafts once they're in the bags and a station is near.", ProfName(skill), value, list));
        }
        return block(tools.empty() ? "materials (farm list)" : "needs a tool: " + tools, 10000u);
    }

    // Station.
    if (si->RequiresSpellFocus)
    {
        if (st.station_cooldown_ms && int32(now - st.station_cooldown_ms) < 0)
            return block("no reachable station near", 10000u);
        GameObject* go = StationNear(p, si->RequiresSpellFocus, 60.0f);
        if (!go && si->RequiresSpellFocus == 4 && p->HasSpell(818) && !p->GetSpellHistory()->HasCooldown(818))   // cooking fire: light one
        {
            if (p->CastSpell(p, 818, CastSpellExtraArgs()) == SPELL_CAST_OK) { st.busy = true; st.blocker = "lighting a fire"; save(); return; }
        }
        if (!go) return block("needs its station near (anvil / forge / fire)", 10000u);
        if (p->GetExactDist2d(go) > 3.5f)
        {
            if (st.walk_since_ms && now - st.walk_since_ms > 30000u)
            {
                st.station_cooldown_ms = (now + 600000u) | 1u;
                return block("station unreachable, retry in 10 min", 10000u);
            }
            Walk(p, go, st, now);
            st.busy = true; st.blocker = "walking to the station"; save();
            return;
        }
    }
    st.walk_since_ms = 0;
    if (p->isMoving()) { p->StopMoving(); st.busy = true; save(); return; }

    SpellCastResult const r = p->CastSpell(p, spell, CastSpellExtraArgs());
    if (r != SPELL_CAST_OK)
    {
        TC_LOG_INFO("playerbot.v2", "[craft] {} cast {} ({}) failed: {}", p->GetName(), spell, step->recipe, uint32(r));
        return block(Trinity::StringFormat("cast of {} failed (result {})", step->recipe, uint32(r)), 15000u);
    }
    ++st.crafted;
    st.busy = true;
    st.blocker = Trinity::StringFormat("crafting {}", step->recipe);
    TC_LOG_INFO("playerbot.v2", "[craft] {} crafts {} ({}) at {} {}/{}", p->GetName(), step->recipe, spell, ProfName(skill), value, cap);
    save();
}

} // namespace Playerbot::Craft
