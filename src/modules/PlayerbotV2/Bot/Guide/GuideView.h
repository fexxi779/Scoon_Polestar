// GuideView - what the Polestar guide follower wants this bot to do now (Scoon's Polestar patch).
// Built on the world thread by Guide::BuildView (GuideFollower.cpp) from the character's guide progress; read by
// idle:guide_follow (GuideRules.cpp), the quest-offer scan and the objective picker (BotSnapshotBuilder.cpp).
#pragma once

#include "Define.h"
#include "ObjectGuid.h"
#include <algorithm>
#include <array>
#include <vector>

namespace Playerbot {

enum class GuideAct : uint8
{
    None = 0,
    Accept,     // take `quest` from npc/object at the goal spot
    Turnin,     // hand in `quest` at npc/object
    Work,       // kill / collect / use / interact / complete / talk on `quest`: walk to the spots, native questing does the rest
    Goto,       // walk to the spot
    Train,      // class trainer `npc` at the spot: learn everything
    GetFp,      // flight master `npc` at the spot: learn the node
    Fly,        // take a flight to taxi `node` from the nearest flight master
    SetHome,    // innkeeper `npc`: bind hearthstone
    Abandon,    // drop `quest`
    Grind,      // reach a level: native questing / grinding until then
    Buy,        // buy `count` of `item` from vendor `npc` at the spot (Scoon 2026-12-01)
};

struct GuideView
{
    bool     active = false;          // a guide drives this bot
    bool     allow_native = false;    // native quest picking is allowed (grind steps, guide finished)
    GuideAct act = GuideAct::None;
    uint32   quest = 0, npc = 0, object = 0, item = 0, node = 0;
    bool     has_pos = false;
    uint32   map = 0;
    float    x = 0.f, y = 0.f, z = 0.f;
    uint32   gen = 0;                 // progress generation (bumps on every step change)
    uint16   step = 0;
    uint8    goal = 0;
    bool     use_goal = false;
    bool     errand = false;
    bool     vendor_errand = false;
    bool     rest_first = false;      // HP or mana low out of combat: no new pull until rested (Scoon 2026-12-13)
    bool     log_mode = false;        // the quest log drives this view, not a guide goal (Guide::LogPick, Scoon 2026-12-13)
    uint32   count = 0;               // Buy: how many more to buy
    uint32   craft_spell = 0;         // Work: a known recipe that makes an item the quest still needs, reagents in the bags
    uint32   craft_focus = 0;         //       the spell focus it needs (a cooking fire is 4), 0 = none        // the goal is a Polestar "use": use `item` (on `npc` when set, else at the spot)
    std::vector<uint32> offer_ok;     // quests the guide takes now (sorted)
    std::vector<uint32> focus;        // quests the picker should prefer (sorted)
    std::vector<std::array<float, 3>> spots;   // hotspots for Work goals (same map)
    // Scoon 2026-12-13: where the quest mobs are (Guide::FindQuestMobs, world thread). The snapshot's enemy list only reaches 40 y,
    // so a quest mob 50-60 y off was never seen and the bot patrolled the guide's map points instead.
    ObjectGuid qt_guid;               // nearest live quest-target creature within 200 y, empty = none
    uint32   qt_entry = 0;
    float    qt_x = 0.f, qt_y = 0.f, qt_z = 0.f;
    bool     qs_set = false;          // else: the nearest spawn point of a quest-target creature on this map (creature table)
    float    qs_x = 0.f, qs_y = 0.f, qs_z = 0.f;
    uint32   qs_entry = 0;
    bool     qt_wanted = false;       // the goal's quest still needs kills / drops / objects (a search applies)
    ObjectGuid qo_guid;               // nearest usable quest object (box, herb, chest ...) within 200 y, empty = none
    uint32   qo_entry = 0;
    float    qo_x = 0.f, qo_y = 0.f, qo_z = 0.f;
    // Scoon 2026-12-13: a detour around idle hostile mobs on the path of the guide's current walk (Guide::PlanWalkDetour, world
    // thread). Applies only to a walk to (det_for_x, det_for_y): walk to (det_x, det_y, det_z) first, then on to the walk's spot.
    bool     det_set = false;
    float    det_for_x = 0.f, det_for_y = 0.f;
    float    det_x = 0.f, det_y = 0.f, det_z = 0.f;

    bool OfferAllowed(uint32 q) const { return allow_native || log_mode || std::binary_search(offer_ok.begin(), offer_ok.end(), q); }
    bool IsFocus(uint32 q) const { return std::binary_search(focus.begin(), focus.end(), q); }

    void reset()
    {
        active = false; allow_native = false; act = GuideAct::None;
        quest = npc = object = item = node = 0;
        has_pos = false; map = 0; x = y = z = 0.f;
        gen = 0; step = 0; goal = 0; use_goal = false; errand = false; vendor_errand = false; rest_first = false; log_mode = false; count = 0; craft_spell = 0; craft_focus = 0;
        offer_ok.clear(); focus.clear(); spots.clear();
        qt_guid.Clear(); qt_entry = 0; qt_x = qt_y = qt_z = 0.f; qs_set = false; qs_x = qs_y = qs_z = 0.f; qs_entry = 0; qt_wanted = false;
        qo_guid.Clear(); qo_entry = 0; qo_x = qo_y = qo_z = 0.f;
        det_set = false; det_for_x = det_for_y = 0.f; det_x = det_y = det_z = 0.f;
    }
};

} // namespace Playerbot
