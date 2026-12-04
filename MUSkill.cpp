#include "MUSkill.h"
#include "DatabaseEnv.h"
#include "Field.h"
#include "QueryResult.h"
#include "Log.h"
#include "SharedDefines.h"
#include <algorithm>
#include <cctype>

namespace
{
    std::unordered_map<uint32, MUSkillDef> s_skills;

    // MU element -> WoW spell school (descriptive only for now):
    //   darkness=Shadow  earth=Nature  wind=Arcane  fire=Fire  water=Frost
    uint8 ParseElement(std::string e, bool& ok)
    {
        std::transform(e.begin(), e.end(), e.begin(),
            [](unsigned char c) { return (char)std::tolower(c); });
        ok = true;
        if (e == "darkness") return SPELL_SCHOOL_SHADOW;
        if (e == "earth")    return SPELL_SCHOOL_NATURE;
        if (e == "wind")     return SPELL_SCHOOL_ARCANE;
        if (e == "fire")     return SPELL_SCHOOL_FIRE;
        if (e == "water")    return SPELL_SCHOOL_FROST;
        ok = false;
        return SPELL_SCHOOL_NORMAL;
    }
}

void LoadMUSkills()
{
    QueryResult result = WorldDatabase.Query(
        "SELECT spell_id, name, archetype, element, is_attack, base_dmg, "
        "eng_per_bonus, mu_range FROM mu_skill");
    if (!result)
    {
        LOG_WARN("module", ">> mu_skill: 0 rows (table empty or missing) -- keeping {} loaded skill(s)",
                 (uint32)s_skills.size());
        return;
    }

    std::unordered_map<uint32, MUSkillDef> loaded;
    do
    {
        Field* f = result->Fetch();
        uint32 spellId = f[0].Get<uint32>();

        MUSkillDef d;
        d.name        = f[1].Get<std::string>();
        d.archetype   = f[2].Get<std::string>();
        bool elemOk   = true;
        d.element     = ParseElement(f[3].Get<std::string>(), elemOk);
        d.isAttack    = f[4].Get<uint8>() != 0;
        d.baseDmg     = f[5].Get<uint32>();
        d.engPerBonus = f[6].Get<uint32>();
        d.muRange     = f[7].Get<uint8>();

        if (!elemOk)
            LOG_WARN("module", ">> mu_skill: spell {} '{}' has unknown element '{}' (use darkness/earth/wind/fire/water)",
                     spellId, d.name, f[3].Get<std::string>());

        loaded[spellId] = std::move(d);
    } while (result->NextRow());

    s_skills = std::move(loaded);
    LOG_INFO("module", ">> Loaded {} MU skill definition(s)", (uint32)s_skills.size());
}

MUSkillDef const* GetMUSkill(uint32 spellId)
{
    auto it = s_skills.find(spellId);
    return it != s_skills.end() ? &it->second : nullptr;
}

std::unordered_map<uint32, MUSkillDef> const& GetMUSkills()
{
    return s_skills;
}
