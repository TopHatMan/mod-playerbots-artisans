/*
 * mod-playerbot-artisans
 *
 * Makes crafter bots act like part of the world: they periodically advertise
 * their trade in Trade/General chat, naming real recipes they actually know.
 * Everything is driven off each bot's LEARNED recipes and current skill, so a
 * level-20 enchanter advertises cheap enchants and a 300 one advertises the good
 * stuff — no hardcoded level assumptions. Leveling itself is already handled by
 * the playerbot factory (skill = level * 5); this is the "be visible" layer.
 */

#include "ScriptMgr.h"
#include "WorldScript.h"
#include "Player.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "SpellMgr.h"
#include "SpellInfo.h"
#include "DBCStores.h"
#include "DBCStructure.h"
#include "SharedDefines.h"
#include "Config.h"
#include "World.h"
#include "GameTime.h"
#include "Playerbots.h"
#include "PlayerbotAI.h"
#include "RandomPlayerbotMgr.h"

#include <algorithm>
#include <map>
#include <set>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

 // Coordinate with the rest of the active-world system: don't advertise a bot
 // that's currently reserved (in a dungeon run, raid sim, or world-PvP event).
#include "BotActivityRegistry.h"

namespace PBArtisans
{
    static bool     Enable = true;
    static uint32   TickSeconds = 45;    // how often a fresh batch of ads goes out
    static uint32   AdsPerTick = 2;     // ads posted per tick (keep low to avoid spam)
    static uint32   MinSkill = 100;   // don't advertise below this skill
    static uint32   AdvertiseCount = 2;     // how many recipes to name per ad
    static uint32   PerBotCooldown = 900;   // seconds before the same bot advertises again
    static bool     UseTradeChannel = true;
    static bool     UseGeneralChannel = false;

    static uint32 _timerMs = 0;
    static std::unordered_map<uint32, uint32> _lastAdvert;   // guidLow -> unix time

    static void LoadConfig()
    {
        Enable = sConfigMgr->GetOption<bool>("PlayerbotArtisans.Enable", true);
        TickSeconds = sConfigMgr->GetOption<uint32>("PlayerbotArtisans.TickSeconds", 45);
        AdsPerTick = sConfigMgr->GetOption<uint32>("PlayerbotArtisans.AdsPerTick", 2);
        MinSkill = sConfigMgr->GetOption<uint32>("PlayerbotArtisans.MinSkill", 100);
        AdvertiseCount = sConfigMgr->GetOption<uint32>("PlayerbotArtisans.AdvertiseCount", 2);
        PerBotCooldown = sConfigMgr->GetOption<uint32>("PlayerbotArtisans.PerBotCooldownSeconds", 900);
        UseTradeChannel = sConfigMgr->GetOption<bool>("PlayerbotArtisans.UseTradeChannel", true);
        UseGeneralChannel = sConfigMgr->GetOption<bool>("PlayerbotArtisans.UseGeneralChannel", false);
        if (TickSeconds < 1)  TickSeconds = 1;
        if (AdsPerTick < 1)   AdsPerTick = 1;
    }

    // Crafting professions we advertise, with the "advertiser noun" and a short
    // call-to-action verb. Gathering skills are intentionally excluded here.
    struct Profession { uint32 skill; char const* noun; char const* verb; };
    static std::vector<Profession> const& Professions()
    {
        static std::vector<Profession> const p = {
            { SKILL_ALCHEMY,       "Alchemist",     "potions/transmutes" },
            { SKILL_BLACKSMITHING, "Blacksmith",    "smithing" },
            { SKILL_ENCHANTING,    "Enchanter",     "enchants" },
            { SKILL_ENGINEERING,   "Engineer",      "gadgets" },
            { SKILL_TAILORING,     "Tailor",        "tailoring" },
            { SKILL_LEATHERWORKING,"Leatherworker", "leatherworking" },
            { SKILL_JEWELCRAFTING, "Jewelcrafter",  "gems/rings" },
            { SKILL_INSCRIPTION,   "Scribe",        "glyphs/scrolls" },
            { SKILL_COOKING,       "Cook",          "cooking" },
        };
        return p;
    }

    struct RecipeAd { std::string name; uint32 diff; };

    // Spell -> trade-skill ability, built once from the DBC.
    static std::map<uint32, SkillLineAbilityEntry const*>& SkillSpellMap()
    {
        static std::map<uint32, SkillLineAbilityEntry const*> m;
        if (m.empty())
            for (SkillLineAbilityEntry const* sla : sSkillLineAbilityStore)
                if (sla)
                    m[sla->Spell] = sla;
        return m;
    }

    // What this bot can actually make in `skillId`: created-item names for crafts,
    // enchant spell names for enchanting. Level-appropriate for free, because the
    // bot only knows recipes its skill has unlocked.
    static std::vector<RecipeAd> KnownRecipes(Player* bot, uint32 skillId)
    {
        std::vector<RecipeAd> out;
        std::map<uint32, SkillLineAbilityEntry const*>& skillSpells = SkillSpellMap();

        for (PlayerSpellMap::const_iterator itr = bot->GetSpellMap().begin(); itr != bot->GetSpellMap().end(); ++itr)
        {
            if (!itr->second || itr->second->State == PLAYERSPELL_REMOVED || !itr->second->Active)
                continue;

            uint32 const spellId = itr->first;
            auto found = skillSpells.find(spellId);
            if (found == skillSpells.end() || !found->second)
                continue;
            SkillLineAbilityEntry const* sla = found->second;
            if (sla->SkillLine != skillId)
                continue;

            SpellInfo const* si = sSpellMgr->GetSpellInfo(spellId);
            if (!si)
                continue;

            for (uint8 i = 0; i < MAX_SPELL_EFFECTS; ++i)
            {
                if (si->Effects[i].Effect == SPELL_EFFECT_CREATE_ITEM)
                {
                    if (ItemTemplate const* p = sObjectMgr->GetItemTemplate(si->Effects[i].ItemType))
                        out.push_back({ p->Name1, sla->TrivialSkillLineRankHigh });
                    break;
                }
                if (si->Effects[i].Effect == SPELL_EFFECT_ENCHANT_ITEM)
                {
                    if (si->SpellName[0] && si->SpellName[0][0])
                        out.push_back({ si->SpellName[0], sla->TrivialSkillLineRankHigh });
                    break;
                }
            }
        }
        return out;
    }

    // Build one ad for the bot's best profession, naming its top recipes. Empty
    // string => nothing worth advertising (no known recipes / below MinSkill).
    static std::string ComposeAd(Player* bot)
    {
        for (Profession const& prof : Professions())
        {
            uint32 const skill = bot->GetSkillValue(prof.skill);
            if (skill < MinSkill)
                continue;

            std::vector<RecipeAd> recipes = KnownRecipes(bot, prof.skill);
            if (recipes.empty())
                continue;

            // Advertise the highest-difficulty (best) recipes it knows.
            std::sort(recipes.begin(), recipes.end(),
                [](RecipeAd const& a, RecipeAd const& b) { return a.diff > b.diff; });

            std::vector<std::string> picks;
            std::set<std::string> seen;
            for (RecipeAd const& r : recipes)
            {
                if (r.name.empty() || !seen.insert(r.name).second)
                    continue;
                picks.push_back(r.name);
                if (picks.size() >= AdvertiseCount)
                    break;
            }
            if (picks.empty())
                continue;

            std::string msg = std::string(prof.noun) + " (" + std::to_string(skill) + ") LFW - ";
            for (size_t i = 0; i < picks.size(); ++i)
            {
                if (i)
                    msg += ", ";
                msg += "[" + picks[i] + "]";
            }
            msg += ". Whisper me for " + std::string(prof.verb) + "!";
            return msg;
        }
        return "";
    }

    static void Advertise(Player* bot)
    {
        PlayerbotAI* ai = GET_PLAYERBOT_AI(bot);
        if (!ai)
            return;
        std::string const msg = ComposeAd(bot);
        if (msg.empty())
            return;

        if (UseTradeChannel)
            ai->SayToChannel(msg, ChatChannelId::TRADE);
        if (UseGeneralChannel)
            ai->SayToChannel(msg, ChatChannelId::GENERAL);

        _lastAdvert[bot->GetGUID().GetCounter()] = uint32(GameTime::GetGameTime().count());
    }

    static bool EligibleNow(Player* p, uint32 now)
    {
        if (!p || !p->IsInWorld() || !p->IsAlive())
            return false;
        if (!sRandomPlayerbotMgr.IsRandomBot(p))
            return false;
        if (BotActivity::IsReserved(p->GetGUID().GetCounter()))
            return false;                                   // busy: in a run or PvP event
        if (p->IsInCombat() || (p->GetMap() && p->GetMap()->IsDungeon()))
            return false;
        auto last = _lastAdvert.find(p->GetGUID().GetCounter());
        if (last != _lastAdvert.end() && now < last->second + PerBotCooldown)
            return false;
        return true;
    }

    static void Tick()
    {
        uint32 const now = uint32(GameTime::GetGameTime().count());
        std::vector<Player*> pool;

        {
            std::shared_lock<std::shared_mutex> lock(*HashMapHolder<Player>::GetLock());
            for (auto const& kv : ObjectAccessor::GetPlayers())
            {
                Player* p = kv.second;
                if (EligibleNow(p, now))
                    pool.push_back(p);
            }
        }

        if (pool.empty())
            return;

        for (uint32 n = 0; n < AdsPerTick && !pool.empty(); ++n)
        {
            uint32 const idx = urand(0, uint32(pool.size() - 1));
            Advertise(pool[idx]);
            pool[idx] = pool.back();
            pool.pop_back();
        }
    }
}

class PlayerbotsArtisansWorldScript : public WorldScript
{
public:
    PlayerbotsArtisansWorldScript() : WorldScript("PlayerbotsArtisansWorldScript") {}

    void OnAfterConfigLoad(bool /*reload*/) override
    {
        PBArtisans::LoadConfig();
    }

    void OnUpdate(uint32 diff) override
    {
        using namespace PBArtisans;
        if (!Enable)
            return;
        _timerMs += diff;
        if (_timerMs < TickSeconds * IN_MILLISECONDS)
            return;
        _timerMs = 0;
        Tick();
    }
};

void AddSC_mod_playerbots_artisans()
{
    new PlayerbotsArtisansWorldScript();
}

// Loader entry point (called from the generated module script loader).
void Addmod_playerbots_artisansScripts()
{
    AddSC_mod_playerbots_artisans();
}
