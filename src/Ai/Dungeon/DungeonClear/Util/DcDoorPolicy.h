/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#ifndef _PLAYERBOT_DCDOORPOLICY_H
#define _PLAYERBOT_DCDOORPOLICY_H

#include <cstddef>

#include "SharedDefines.h"

// Pure, testable kernel answering "could a player at this bot's keyboard satisfy
// this lock?" Mirrors the lock adjudication of core's GameObject::CanBeReportedUsedBy
// (GameObject.cpp:1833) and GameObject::CanBeUsedDirectlyBy (GameObject.cpp:1796):
//
//   - A lock entry with NO typed slots at all (e.g. lock 85, the Deadmines
//     Factory/Foundry/Mast Room doors) imposes no requirement; anyone opens it.
//   - A LOCK_KEY_ITEM slot is satisfied by holding the key item (subject to
//     GameObject::CanBeUsedDirectlyBy's extra refusal of keys whose on-use spell
//     has SPELL_EFFECT_OPEN_LOCK, which the live caller enforces via core).
//   - A LOCK_KEY_SPELL slot with SPELL_EFFECT_OPEN_LOCK and a bare-hands
//     LOCK_KEY_SKILL slot (Quick/Slow Open, kneeling, attacking variants) are
//     satisfied regardless of GO_FLAG_LOCKED — core checks GO_FLAG_LOCKED only
//     for whether to inspect the lock, not to suppress those slots.
//   - LOCK_KEY_SKILL with LOCKTYPE_PICKLOCK needs the bot's lockpicking skill;
//     consumable/profession locktypes (blasting, engineering, gathering) are
//     never satisfied here, so a door gated only by those parks and asks the human.
namespace DcDoorPolicy
{
    // One decoded Lock.dbc case: LOCK_KEY_* discriminator, its Index (item
    // entry for ITEM, spell id for SPELL, LockType for SKILL), and the
    // required skill value.
    struct LockSlot
    {
        uint8 keyType = 0;
        uint32 index = 0;
        uint32 requiredSkill = 0;
    };

    constexpr std::size_t LOCK_SLOT_COUNT = 8;  // MAX_LOCK_CASE

    // Locktypes any player performs empty-handed by clicking. CLOSE variants
    // included: a slot authored as Quick/Slow Close is still a bare-hands
    // interaction on the same door.
    inline bool IsBareHandsLockType(uint32 lockType)
    {
        switch (lockType)
        {
            case LOCKTYPE_OPEN:
            case LOCKTYPE_CLOSE:
            case LOCKTYPE_QUICK_OPEN:
            case LOCKTYPE_QUICK_CLOSE:
            case LOCKTYPE_OPEN_KNEELING:
            case LOCKTYPE_OPEN_ATTACKING:
            case LOCKTYPE_SLOW_OPEN:
            case LOCKTYPE_SLOW_CLOSE:
                return true;
            default:
                return false;
        }
    }

    // Slot walk mirroring core's lock checks: any satisfied slot opens; a lock
    // whose slots are all untyped imposed no requirement and opens for anyone.
    //
    //   hasKeyItem        — callable, uint32 item entry -> bool (in the bot's bags).
    //   hasOpenLockSpell  — callable, uint32 spell id -> bool with SPELL_EFFECT_OPEN_LOCK.
    //   lockpickSkill     — the bot's lockpicking value, or -1 when unskilled.
    template <typename HasItemFn, typename HasOpenLockSpellFn>
    bool CanOpenSlots(LockSlot const* slots, std::size_t count,
                      HasItemFn&& hasKeyItem, HasOpenLockSpellFn&& hasOpenLockSpell,
                      int32 lockpickSkill)
    {
        bool requirementSeen = false;
        for (std::size_t i = 0; i < count; ++i)
        {
            LockSlot const& slot = slots[i];
            switch (slot.keyType)
            {
                case LOCK_KEY_ITEM:
                    if (slot.index && hasKeyItem(slot.index))
                        return true;
                    requirementSeen = true;
                    break;
                case LOCK_KEY_SPELL:
                    requirementSeen = true;
                    if (slot.index && hasOpenLockSpell(slot.index))
                        return true;
                    break;
                case LOCK_KEY_SKILL:
                    requirementSeen = true;
                    if (slot.index == LOCKTYPE_PICKLOCK)
                    {
                        if (lockpickSkill >= 0 &&
                            lockpickSkill >= static_cast<int32>(slot.requiredSkill))
                            return true;
                    }
                    else if (IsBareHandsLockType(slot.index))
                        return true;
                    // Consumable / profession locktypes: never satisfied here.
                    break;
                default:
                    break;
            }
        }
        return !requirementSeen;
    }
}

#endif
