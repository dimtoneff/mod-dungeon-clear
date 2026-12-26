/*
 * mod-dungeon-clear — BetterLootRollAction.cpp
 */

#include "BetterLootRollAction.h"

#include <utility>
#include <vector>

#include "Group.h"
#include "LootMgr.h"
#include "ObjectMgr.h"
#include "PlayerbotAIConfig.h"
#include "Playerbots.h"
#include "RandomItemMgr.h"
#include "StatsWeightCalculator.h"
#include "Ai/Dungeon/DungeonClear/Settings/DcSettings.h"
#include "Ai/Dungeon/DungeonClear/Util/DcPlayerbotCompat.h"
#include "Util/DcPlayerbotsConfig.h"

namespace
{
    // RandomItemMgr::CanEquip{Weapon,Armor} reordered their parameters between
    // playerbots branches: stock master is (clazz, [level,] proto); test-staging
    // is (proto, clazz[, level]). SFINAE-dispatch to whichever overload links so
    // the module compiles against either API.
    template <typename Mgr>
    auto DcCanEquipWeapon(Mgr& mgr, uint8 clazz, ItemTemplate const* proto, int)
        -> decltype(mgr.CanEquipWeapon(proto, clazz))
    {
        return mgr.CanEquipWeapon(proto, clazz);
    }
    template <typename Mgr>
    auto DcCanEquipWeapon(Mgr& mgr, uint8 clazz, ItemTemplate const* proto, long)
        -> decltype(mgr.CanEquipWeapon(clazz, proto))
    {
        return mgr.CanEquipWeapon(clazz, proto);
    }

    template <typename Mgr>
    auto DcCanEquipArmor(Mgr& mgr, uint8 clazz, uint32 level, ItemTemplate const* proto, int)
        -> decltype(mgr.CanEquipArmor(proto, clazz, level))
    {
        return mgr.CanEquipArmor(proto, clazz, level);
    }
    template <typename Mgr>
    auto DcCanEquipArmor(Mgr& mgr, uint8 clazz, uint32 level, ItemTemplate const* proto, long)
        -> decltype(mgr.CanEquipArmor(clazz, level, proto))
    {
        return mgr.CanEquipArmor(clazz, level, proto);
    }
}

bool DcLootRoll::IsVotablePendingRoll(Roll const* roll, Player* bot)
{
    if (!roll || !bot)
        return false;

    // FIRST, because it is what CountRollVote depends on before anything else:
    // it resolves the roll through Group::GetRoll, which matches on
    // `itemGUID == Guid && isValid()` (Group.cpp:2680). A Roll whose Loot has
    // been destroyed is INVALIDATED but stays in the group's RollId list, so it
    // is still handed out by GetRolls() and still looks answerable from the
    // outside — `getLoot()` just returns null for it, which is precisely why the
    // empty-items guard below waves it through.
    //
    // This is the common flavour in practice: the first fix shipped without it
    // and the starvation bound still tripped 21 times in tp-20260831-134433-1,
    // every one of them an invalidated roll rather than an emptied one.
    if (!roll->isValid())
        return false;

    auto const voteItr = roll->playerVote.find(bot->GetGUID());
    if (voteItr == roll->playerVote.end() || voteItr->second != NOT_EMITED_YET)
        return false;

    // Roll::IsVoteAllowed (Group.cpp:120) enforces rollVoteMask and
    // _disallowedNeedPlayers via CanPlayerNeed. If no choice is allowed,
    // CountRollVote (Group.cpp:1585) refuses every vote and this roll can only
    // settle when the deferred timeout drains it, so asking every tick is a
    // livelock.
    ObjectGuid const botGuid = bot->GetGUID();
    if (!roll->IsVoteAllowed(botGuid, ROLL_PASS) &&
        !roll->IsVoteAllowed(botGuid, ROLL_GREED) &&
        !roll->IsVoteAllowed(botGuid, ROLL_NEED) &&
        !roll->IsVoteAllowed(botGuid, ROLL_DISENCHANT))
        return false;

    // Group.cpp:1587. A loot object that exists but has been emptied — the
    // corpse looted out from under a still-open roll window — makes
    // CountRollVote bail before it records anything, so a vote here can never
    // land and asking for one every tick is a livelock, not a retry.
    // getLoot() is not const-qualified, but only reads the reference. The cast
    // lets this take the Roll const* that Group::GetRolls() hands out on the
    // upstream-shaped core (AC #27579).
    if (Loot* loot = const_cast<Roll*>(roll)->getLoot())
        if (loot->items.empty() && loot->quest_items.empty())
            return false;

    // The action's own no-vote path: it skips a roll whose template does not
    // resolve, so such a roll must not be reported votable either.
    return sObjectMgr->GetItemTemplate(roll->itemid) != nullptr;
}

namespace
{
    // Downgrade a refused Need/Disenchant to Greed, then Pass, using the same
    // Roll::IsVoteAllowed check CountRollVote applies before recording a vote.
    // MAX_ROLL_TYPE means no allowed choice (never passed to CountRollVote).
    RollVote ResolveAllowedVote(Roll const* roll, ObjectGuid botGuid, RollVote vote)
    {
        if (roll->IsVoteAllowed(botGuid, vote))
            return vote;
        if (vote != ROLL_GREED && roll->IsVoteAllowed(botGuid, ROLL_GREED))
            return ROLL_GREED;
        if (roll->IsVoteAllowed(botGuid, ROLL_PASS))
            return ROLL_PASS;

        return MAX_ROLL_TYPE;
    }
}

bool DungeonClearBetterLootRollAction::isUseful()
{
    // Only intercept self-bots (master == bot). A bot driven for a separate
    // human master keeps stock rolling — its vote is its own GUID, no conflict.
    if (DcPlayerbotCompat::IsSelfBot(bot) && DcSettings::GetBool(bot, "BetterLootRolling"))
        return false;  // bot-self: cast no vote so the human gets to roll

    return LootRollAction::isUseful();
}

bool DungeonClearBetterLootRollAction::Execute(Event event)
{
    if (!DcSettings::GetBool(bot, "BetterLootRolling"))
        return LootRollAction::Execute(event);

    // The self-bot suppression isUseful() already applies, repeated here
    // because the engine's queued basket outlives the trigger that filled it:
    // an action queued while it was useful still runs after isUseful() would
    // refuse it, so a gate that exists only in isUseful() is not a gate.
    if (DcPlayerbotCompat::IsSelfBot(bot))
        return false;

    Group* group = bot->GetGroup();
    if (!group)
        return false;

    // Decide every pending roll first and vote afterwards. A vote that
    // completes a roll destroys it — Group::CountRollVote calls CountTheRoll,
    // which erases the entry and deletes the Roll — so no Roll* may be read
    // after any vote has been cast.
    std::vector<std::pair<ObjectGuid, RollVote>> decided;
    bool votable = false;
    for (Roll const* roll : group->GetRolls())
    {
        // One predicate with the trigger — see DcLootRoll::IsVotablePendingRoll.
        // It also screens the roll CountRollVote would refuse, which this loop
        // must skip for its own sake: `decided` is what makes Execute report
        // true, so queuing a vote that can never be recorded would keep this
        // action owning the tick forever.
        if (!DcLootRoll::IsVotablePendingRoll(roll, bot))
            continue;
        votable = true;

        ItemTemplate const* proto = sObjectMgr->GetItemTemplate(roll->itemid);
        // Anything that is not the over-level case is stock's to answer, and
        // the pass below answers it — leave the vote unemitted for now.
        if (!IsFutureWearable(proto))
            continue;

        int32 randomProperty = 0;
        if (roll->itemRandomPropId)
            randomProperty = roll->itemRandomPropId;
        else if (roll->itemRandomSuffix)
            randomProperty = -((int)roll->itemRandomSuffix);

        RollVote vote = CalculateFutureVote(proto, randomProperty);

        // Same post-processing as stock LootRollAction::Execute.
        if (vote == NEED)
        {
            if (DC_PB_CONFIG(LootNeedRollLevel, lootNeedRollLevel) == 0 || RollUniqueCheck(proto, bot))
                vote = PASS;
            else if (DC_PB_CONFIG(LootNeedRollLevel, lootNeedRollLevel) == 1)
                vote = GREED;
        }
        else if (vote == GREED && !DC_PB_CONFIG(LootGreedRollLevel, lootGreedRollLevel))
            vote = PASS;

        switch (group->GetLootMethod())
        {
            case MASTER_LOOT:
            case FREE_FOR_ALL:
                vote = PASS;
                break;
            default:
                break;
        }

        RollVote const allowed = ResolveAllowedVote(roll, bot->GetGUID(), vote);
        if (allowed != MAX_ROLL_TYPE)
            decided.emplace_back(roll->itemGUID, allowed);
    }

    bool landed = false;
    for (auto const& [itemGuid, vote] : decided)
        if (group->CountRollVote(bot->GetGUID(), itemGuid, vote))
            landed = true;

    // Then stock, for every roll this pass left alone. Upstream #2496 turned
    // that from one item per Execute into all of them, and matching it is the
    // point: a five-item boss drop used to hold the action slot for five ticks
    // (this action runs off a per-tick trigger, not stock's random one), which
    // is exactly the starvation the one-action-per-tick rule warns about.
    // The rolls voted above are skipped there — CountRollVote has moved them
    // off NOT_EMITED_YET. Stock reports success for any pending roll it visited,
    // including ones the shared predicate refuses, so only call it when at
    // least one roll here is genuinely votable.
    bool const stockVoted = votable && LootRollAction::Execute(event);
    return landed || stockVoted;
}

bool DungeonClearBetterLootRollAction::IsFutureWearable(ItemTemplate const* proto) const
{
    if (proto->Class != ITEM_CLASS_WEAPON && proto->Class != ITEM_CLASS_ARMOR)
        return false;

    if (proto->RequiredLevel <= bot->GetLevel())
        return false;

    // Relics first: the fork core's CanUseItem lets any class use any relic
    // (only its BotCanUseItem, now gone, added these), and every relic is
    // class-locked, so without them a paladin greeds an idol "to grow into".
    // Upstream's CanUseItem already refuses them (AC #27530); harmless there.
    if (proto->Class == ITEM_CLASS_ARMOR)
    {
        switch (proto->SubClass)
        {
            case ITEM_SUBCLASS_ARMOR_IDOL:
                if (!bot->IsClass(CLASS_DRUID, CLASS_CONTEXT_EQUIP_RELIC))
                    return false;
                break;
            case ITEM_SUBCLASS_ARMOR_TOTEM:
                if (!bot->IsClass(CLASS_SHAMAN, CLASS_CONTEXT_EQUIP_RELIC))
                    return false;
                break;
            case ITEM_SUBCLASS_ARMOR_LIBRAM:
                if (!bot->IsClass(CLASS_PALADIN, CLASS_CONTEXT_EQUIP_RELIC))
                    return false;
                break;
            case ITEM_SUBCLASS_ARMOR_SIGIL:
                if (!bot->IsClass(CLASS_DEATH_KNIGHT, CLASS_CONTEXT_EQUIP_RELIC))
                    return false;
                break;
            default:
                break;
        }
    }

    // CanUseItem checks faction, class/race, skill and spell BEFORE level, so
    // this exact error means the level requirement is the only blocker.
    return bot->CanUseItem(proto) == EQUIP_ERR_CANT_EQUIP_LEVEL_I;
}

RollVote DungeonClearBetterLootRollAction::CalculateFutureVote(ItemTemplate const* proto, int32 randomProperty)
{
    // Proficiency judged at the item's required level, not the bot's current
    // one — a 35 warrior WILL wear level-42 plate (plate unlocks at 40).
    bool proficient = proto->Class == ITEM_CLASS_WEAPON
        ? DcCanEquipWeapon(sRandomItemMgr, bot->getClass(), proto, 0)
        : DcCanEquipArmor(sRandomItemMgr, bot->getClass(), proto->RequiredLevel, proto, 0);

    if (!proficient)
        return GREED;  // never their gear, but still vendor/AH value

    StatsWeightCalculator calculator(bot);
    calculator.SetItemSetBonus(false);
    calculator.SetOverflowPenalty(false);

    if (sRandomPlayerbotMgr.IsSpecPvp(bot->GetGUID().GetCounter(), bot->getClass()))
        calculator.SetPvpSpec(true);

    return calculator.CalculateItem(proto->ItemId, randomProperty) > 0 ? NEED : GREED;
}
