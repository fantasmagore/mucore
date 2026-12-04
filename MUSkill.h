#ifndef MU_SKILL_H
#define MU_SKILL_H

#include "Define.h"
#include <string>
#include <unordered_map>

// ============================================================
//  MU skill definitions (data-driven, loaded from world DB `mu_skill`)
//
//  One row per MU spell id. Replaces the old hardcoded s_muSkills table in
//  mod_mucore.cpp. Edit the table and run .mureload -- no rebuild needed.
//
//  archetype is informational for now (single_target, ground_zone,
//  moving_zone, orbit, self_aoe, beam, movement, helper). Later steps will
//  route casts by it; today it is only stored, logged and shown by .muskill.
// ============================================================
struct MUSkillDef
{
    uint32      baseDmg     = 0;   // flat skill damage added on top of character damage
    uint32      engPerBonus = 0;   // +1 base dmg per this many ENERGY (0 = no scaling)
    uint8       element     = 0;   // WoW spell school (SPELL_SCHOOL_*) -- descriptive only
    bool        isAttack    = false;
    std::string name;
    std::string archetype;
    uint8       muRange     = 0;   // MU range units (yards = muRange * MU_RANGE_TO_YARDS)
};

// (Re)load mu_skill from the world DB. If the query returns nothing the
// previously loaded definitions are kept and a warning is logged.
void LoadMUSkills();

// nullptr if the spell id is not a registered MU skill.
MUSkillDef const* GetMUSkill(uint32 spellId);

std::unordered_map<uint32, MUSkillDef> const& GetMUSkills();

#endif // MU_SKILL_H
