// Wardrobe: `.wardrobe ...` is a TEMPORARY look; `.changerace` / `.changefaction` / `.changename` are the REAL changes (offered at the character selection screen).
//
// .wardrobe: change how your character looks (race, gender, hair ...), temporarily.
//
//   .wardrobe <race> [male|female]     .wardrobe orc female        .wardrobe blood elf         (also gives a random valid hair / face / skin for that race)
//   .wardrobe <male|female>            same race, other gender
//   .wardrobe random                   a random valid hair, face, skin ... for the look you have now
//   .wardrobe hair|color|face|skin|beard [number]     change just that part (no number = a random valid one); the valid numbers are listed when you give a wrong one
//   .wardrobe reset                    back to your real look
//
// The race / gender is the MODEL (the display id from the game's own ChrRaces data). Hair, face, skin, hair color and facial hair are the character's
// PLAYER_BYTES fields, validated against the game's CharSections data for the race and gender you look like.
// NOTHING IS SAVED. The model is not stored at all (the core saves the real gender from PLAYER_BYTES_3). The hair fields ARE stored by the core, so this module
// puts the real values back for every character save (OnPlayerSave runs just before the character row is written) and re-applies the chosen look a moment later,
// and forgets everything at logout. A server crash can therefore never leave a changed look in the database.
#include "ModWardrobe.h"
#include "Chat.h"
#include "Config.h"
#include "DatabaseEnv.h"
#include "DBCStores.h"
#include "GameTime.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "ReputationMgr.h"
#include "ScriptMgr.h"
#include <algorithm>
#include <cctype>
#include <string>
#include <unordered_map>
#include <vector>

using namespace Acore::ChatCommands;

namespace
{
    struct RaceName { char const* word; uint8 race; char const* shown; };
    constexpr RaceName RACES[] =
    {
        { "human", RACE_HUMAN, "Human" }, { "orc", RACE_ORC, "Orc" }, { "dwarf", RACE_DWARF, "Dwarf" }, { "nightelf", RACE_NIGHTELF, "Night Elf" },
        { "undead", RACE_UNDEAD_PLAYER, "Undead" }, { "forsaken", RACE_UNDEAD_PLAYER, "Undead" }, { "tauren", RACE_TAUREN, "Tauren" }, { "gnome", RACE_GNOME, "Gnome" },
        { "troll", RACE_TROLL, "Troll" }, { "bloodelf", RACE_BLOODELF, "Blood Elf" }, { "draenei", RACE_DRAENEI, "Draenei" },
    };

    // what this module remembers about a player who changed their look (world thread only, so no locking); erased at logout
    struct Look
    {
        uint8  shownRace = 0;            // the race / gender the character looks like now
        uint8  shownGender = 0;
        bool   featuresChanged = false;  // hair / face / skin ... differ from the real ones
        uint32 realBytes = 0;            // the real PLAYER_BYTES (skin, face, hair style, hair color)
        uint8  realFacial = 0;           // the real facial hair (PLAYER_BYTES_2, byte 0)
        bool   swapped = false;          // the real values are in the fields right now (a save is happening); the look is re-applied by an event
        uint32 lookBytes = 0;            // the chosen values, kept while swapped
        uint8  lookFacial = 0;
        uint32 fakeLangSpell = 0;        // the language spell the CLIENT has been told it knows (see SyncClientLanguage)
        uint32 fixToken = 0;             // identifies the running ScheduleFactionDisplayFix sequence; a newer one (or a reset) makes the older steps do nothing
    };
    std::unordered_map<ObjectGuid, Look> g_looks;

    // LOCKOUT: when the last change of each player was made (game time, ms); a new change has to wait Wardrobe.Look.LockoutSeconds. Gives the client time to catch up
    // with the race byte / language / hair it was just sent. Dropped at logout.
    std::unordered_map<ObjectGuid, uint32> g_lastChangeMs;
    uint32 NowMs() { return uint32(GameTime::GetGameTimeMS().count()); }

    // true (and the player is told) when a change of the RACE / GENDER look came too soon after the last one. Only those need the wait: they move the race byte and the
    // borrowed language the client works from. Hair / color / face / skin / beard changes never touch either, so they are never locked.
    bool LockedOut(ChatHandler* handler, Player* player)
    {
        uint32 const lockMs = sConfigMgr->GetOption<uint32>("Wardrobe.Look.LockoutSeconds", 2) * 1000;
        auto last = g_lastChangeMs.find(player->GetGUID());
        if (!lockMs || last == g_lastChangeMs.end() || NowMs() - last->second >= lockMs)
            return false;
        handler->PSendSysMessage("Please wait {} more second(s) before changing your race or gender look again (your game needs a moment to catch up). Hair, color, face, skin and beard changes need no wait.",
            (lockMs - (NowMs() - last->second) + 999) / 1000);
        handler->SetSentErrorMessage(true);
        return true;
    }

    std::string Lower(std::string text)
    {
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return std::tolower(c); });
        return text;
    }

    // ---------------------------------------------------------------- CharSections: which values exist for a race and gender
    std::vector<CharSectionsEntry const*> Sections(uint8 race, uint8 gender, uint32 type)
    {
        std::vector<CharSectionsEntry const*> out;
        for (uint32 i = 0; i < sCharSectionsStore.GetNumRows(); ++i)
            if (CharSectionsEntry const* e = sCharSectionsStore.LookupEntry(i))
                if (e->RaceID == race && e->SexID == gender && e->BaseSection == type && (e->Flags & SECTION_FLAG_PLAYER))
                    out.push_back(e);
        return out;
    }

    template <typename Pred>
    std::vector<uint8> Values(std::vector<CharSectionsEntry const*> const& list, bool useVariation, Pred pred)
    {
        std::vector<uint8> out;
        for (CharSectionsEntry const* e : list)
            if (pred(e))
            {
                uint8 const v = uint8(useVariation ? e->VariationIndex : e->ColorIndex);
                if (std::find(out.begin(), out.end(), v) == out.end())
                    out.push_back(v);
            }
        std::sort(out.begin(), out.end());
        return out;
    }

    uint8 Random(std::vector<uint8> const& v, uint8 fallback = 0)
    {
        return v.empty() ? fallback : v[urand(0, uint32(v.size() - 1))];
    }

    bool Has(std::vector<uint8> const& v, uint8 x) { return std::find(v.begin(), v.end(), x) != v.end(); }

    std::string List(std::vector<uint8> const& v)
    {
        std::string s;
        for (uint8 x : v)
            s += (s.empty() ? "" : ", ") + std::to_string(x);
        return s.empty() ? "none" : s;
    }

    struct Features { uint8 skin, face, hair, color, facial; };

    Features Current(Player* p)
    {
        return { p->GetByteValue(PLAYER_BYTES, 0), p->GetByteValue(PLAYER_BYTES, 1), p->GetByteValue(PLAYER_BYTES, 2), p->GetByteValue(PLAYER_BYTES, 3),
                 p->GetByteValue(PLAYER_BYTES_2, 0) };
    }

    // a random, valid set for a race and gender
    Features RandomFeatures(uint8 race, uint8 gender)
    {
        Features f{ 0, 0, 0, 0, 0 };
        auto const skins = Sections(race, gender, SECTION_TYPE_SKIN);
        f.skin = Random(Values(skins, false, [](CharSectionsEntry const*) { return true; }));
        auto const faces = Sections(race, gender, SECTION_TYPE_FACE);
        f.face = Random(Values(faces, true, [&](CharSectionsEntry const* e) { return e->ColorIndex == f.skin; }));
        auto const hairs = Sections(race, gender, SECTION_TYPE_HAIR);
        if (!hairs.empty())
        {
            CharSectionsEntry const* h = hairs[urand(0, uint32(hairs.size() - 1))];
            f.hair = uint8(h->VariationIndex);
            f.color = uint8(h->ColorIndex);
        }
        auto const beards = Sections(race, gender, SECTION_TYPE_FACIAL_HAIR);
        auto beardIdx = Values(beards, true, [&](CharSectionsEntry const* e) { return e->ColorIndex == f.color; });
        if (beardIdx.empty())
            beardIdx = Values(beards, true, [](CharSectionsEntry const*) { return true; });
        f.facial = Random(beardIdx);
        return f;
    }

    // putting values on the character. A new set cancels a pending "put the look back after the save".
    void Put(Player* p, Look& look, Features const& f)
    {
        if (!look.featuresChanged)                       // first change: remember what the character really has
        {
            look.realBytes = p->GetUInt32Value(PLAYER_BYTES);
            look.realFacial = p->GetByteValue(PLAYER_BYTES_2, 0);
            look.featuresChanged = true;
        }
        look.swapped = false;
        p->SetByteValue(PLAYER_BYTES, 0, f.skin);
        p->SetByteValue(PLAYER_BYTES, 1, f.face);
        p->SetByteValue(PLAYER_BYTES, 2, f.hair);
        p->SetByteValue(PLAYER_BYTES, 3, f.color);
        p->SetByteValue(PLAYER_BYTES_2, 0, f.facial);
    }

    // .wardrobe help: everything the command can do, plus what this server allows
    void Help(ChatHandler* handler)
    {
        handler->SendSysMessage("|cff66ccff.wardrobe|r changes how your character looks. It is temporary: it ends when you log out, and .wardrobe reset ends it now.");
        handler->SendSysMessage("  .wardrobe <race> [male|female]    e.g.  .wardrobe orc female   .wardrobe blood elf   (gives a random valid hair / face / skin for that race)");
        handler->SendSysMessage("  .wardrobe <race> [male|female] <skin> <face> <hair> <color> <facial>    everything in one go, e.g.  .wardrobe night elf female 1 2 3 4   (give as many numbers as you like, in this order; .wardrobe info lists the valid ones)");
        handler->SendSysMessage("  .wardrobe <skin> <face> <hair> <color> <facial>                          just the numbers, for the look you have now");
        handler->SendSysMessage("  .wardrobe <male|female>           keep the race you look like now, change the gender");
        handler->SendSysMessage("  .wardrobe random                  a random valid hair, face, skin ... for the look you have now");
        handler->SendSysMessage("  .wardrobe hair|color|face|skin|beard [number]    change one part (\"facial hair\" = beard). No number = a random valid one; a wrong number lists the valid ones");
        handler->SendSysMessage("  .wardrobe info                    your current numbers: race, gender, skin, face, hair, hair color, facial hair (and the valid choices)");
        handler->SendSysMessage("  .wardrobe reset                   back to your real look (always free)");
        handler->SendSysMessage("Races: human, orc, dwarf, night elf, undead, tauren, gnome, troll, blood elf, draenei.");
        handler->SendSysMessage("'beard' is the facial hair slot: beards, horns, tusks, earrings or markings, depending on the race.");
        uint32 const cost = sConfigMgr->GetOption<uint32>("Wardrobe.Cost", 0);
        handler->PSendSysMessage("Here: a change costs {}. Other factions' races: {}. Inside battlegrounds / arenas: {}.",
            cost ? std::to_string(cost) + " copper" : std::string("nothing"),
            sConfigMgr->GetOption<bool>("Wardrobe.AllowOppositeFaction", true) ? "allowed" : "not allowed",
            sConfigMgr->GetOption<bool>("Wardrobe.AllowInBattleground", false) ? "allowed" : "not allowed");
        auto const on = [](char const* key) { return sConfigMgr->GetOption<bool>(key, false) ? "ON" : "off"; };
        handler->PSendSysMessage("Switched on here: .wardrobe {} | .changerace {} | .changefaction {} | .changename {}", on("Wardrobe.Look.Enable"), on("Wardrobe.ChangeRace.Enable"),
            on("Wardrobe.ChangeFaction.Enable"), on("Wardrobe.ChangeName.Enable"));
        handler->SendSysMessage("Not possible while mounted, shapeshifted or transformed. .wardrobe never changes your real race, gender, faction or spells.");
        handler->SendSysMessage("|cff66ccffThe REAL change|r (permanent, like the paid service): .changerace / .changefaction / .changename, then log out to the character selection screen and confirm there. Add 'cancel' to withdraw it.");
    }

    // LANGUAGE. The client builds its list of speakable languages from the race byte plus the languages the character really knows: an orc look on a night elf gives an
    // EMPTY list (measured in the client: GetNumLanguages() = 0, default language Orcish), and the client then refuses to send anything, dot commands included
    // ("You cannot speak that language", a client string). So while the look is a race of the OTHER faction the client is told, with a learned-spell packet only (nothing
    // is learned on the server, nothing is saved), that it knows that faction's language (Common 668 / Orcish 669); it is withdrawn the same way. The packet is sent a moment
    // after the race byte change, because the client refreshes its language list (and the chat box language) when the spell list changes. The server side is in
    // WardrobePlayerScript: it lets such a message through and sends it in the character's real language.
    constexpr uint32 SPELL_LANG_COMMON = 668, SPELL_LANG_ORCISH = 669;

    void ScheduleClientLanguage(Player* player, uint32 have, uint32 need)
    {
        if (have == need)
            return;
        ObjectGuid const guid = player->GetGUID();
        player->m_Events.AddEventAtOffset([guid, have, need]()
        {
            if (Player* p = ObjectAccessor::FindPlayer(guid))
            {
                if (have)
                    p->SendLearnPacket(have, false);
                if (need)
                    p->SendLearnPacket(need, true);
            }
        }, Milliseconds(700));
    }

    // REPUTATION / FACTION COLORS. The client works out the standings (and with them the colors of friendly / hostile NPCs) from the race value it holds, and only redoes that when
    // it gets the reputation list again: after `.wardrobe reset` (or a look of the same faction) the race was right again but your own faction's NPCs stayed red and the reputation
    // panel stayed Hostile until a relog (seen in testing; the server's values were never wrong). So the list is sent again a moment after the race value changed back.
    void ScheduleReputationRefresh(Player* player)
    {
        ObjectGuid const guid = player->GetGUID();
        player->m_Events.AddEventAtOffset([guid]()
        {
            if (Player* p = ObjectAccessor::FindPlayer(guid))
            {
                p->GetReputationMgr().SendInitialReputations();
                p->GetReputationMgr().SendForceReactions();
            }
        }, Milliseconds(900));
    }

    // FACTION DISPLAY AFTER A MAP CHANGE. With a look of the OTHER faction, the client works the standings out from the race value whenever it enters a world (zone / instance /
    // battleground change): your own faction's NPCs showed red and the reputation panel showed Hostile (seen in testing; it does not happen when morphing in place, and a reset or
    // a relog clears it). To get your TRUE faction shown, a moment after the map change the client is shown the real race value, sent the reputation list (it computes the
    // standings with the real race), and then gets the look's race value back; it does not recompute when the value changes back. Cost: for about a second the skin textures look
    // wrong and a typed line can be refused. Every step checks that the same look is still active.
    void ScheduleFactionDisplayFix(Player* player, Look& look)
    {
        if (!look.shownRace || Player::TeamIdForRace(look.shownRace) == Player::TeamIdForRace(player->getRace(true)))
            return;
        uint32 const token = ++look.fixToken;
        ObjectGuid const guid = player->GetGUID();
        auto step = [guid, token](auto&& action)
        {
            return [guid, token, action]()
            {
                Player* p = ObjectAccessor::FindPlayer(guid);
                auto it = g_looks.find(guid);
                if (p && it != g_looks.end() && it->second.fixToken == token && it->second.shownRace)
                    action(p, it->second);
            };
        };
        // 1: the real race value
        player->m_Events.AddEventAtOffset(step([](Player* p, Look&) { p->SetByteValue(UNIT_FIELD_BYTES_0, 0, p->getRace(true)); }), Milliseconds(1500));
        // 2: the reputation list, now worked out with the real race
        player->m_Events.AddEventAtOffset(step([](Player* p, Look&)
        {
            p->GetReputationMgr().SendInitialReputations();
            p->GetReputationMgr().SendForceReactions();
        }), Milliseconds(2200));
        // 3: the look's race value again (the skin follows the model), and the borrowed language once more so the chat works
        player->m_Events.AddEventAtOffset(step([](Player* p, Look& l)
        {
            p->SetByteValue(UNIT_FIELD_BYTES_0, 0, l.shownRace);
            if (l.fakeLangSpell)
            {
                ObjectGuid const g = p->GetGUID();
                p->m_Events.AddEventAtOffset([g, spell = l.fakeLangSpell]()
                {
                    if (Player* q = ObjectAccessor::FindPlayer(g))
                        q->SendLearnPacket(spell, true);
                }, Milliseconds(700));
            }
        }), Milliseconds(2900));
    }

    void SyncClientLanguage(Player* player, Look& look)
    {
        uint32 need = 0;
        if (look.shownRace && Player::TeamIdForRace(look.shownRace) != Player::TeamIdForRace(player->getRace(true)))
            need = Player::TeamIdForRace(look.shownRace) == TEAM_ALLIANCE ? SPELL_LANG_COMMON : SPELL_LANG_ORCISH;
        uint32 const have = look.fakeLangSpell;
        look.fakeLangSpell = need;
        ScheduleClientLanguage(player, have, need);
    }

    void Usage(ChatHandler* handler)
    {
        handler->SendSysMessage("Usage: .wardrobe <race> [male|female] [skin face hair color facial]   .wardrobe <male|female>   .wardrobe random   .wardrobe reset   .wardrobe help");
        handler->SendSysMessage("       .wardrobe hair|color|face|skin|beard [number]   (no number = a random valid one)");
        handler->SendSysMessage("Races: human, orc, dwarf, night elf, undead, tauren, gnome, troll, blood elf, draenei. The look lasts until you log out.");
    }
}

void Info(ChatHandler* handler, Player* player);

bool WardrobeChangeFlag(ChatHandler* handler, std::vector<std::string_view> const& rest, AtLoginFlags flag, char const* what, std::string const& key);

class WardrobeCommand : public CommandScript
{
public:
    WardrobeCommand() : CommandScript("WardrobeCommand") { }

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable commandTable =
        {
            { "wardrobe",      HandleLook,          SEC_PLAYER, Console::No },
            { "changerace",    HandleChangeRace,    SEC_PLAYER, Console::No },
            { "changefaction", HandleChangeFaction, SEC_PLAYER, Console::No },
            { "changename",    HandleChangeName,    SEC_PLAYER, Console::No },
        };
        return commandTable;
    }

    static void ResetAll(Player* player)
    {
        auto it = g_looks.find(player->GetGUID());
        uint32 fakeLang = 0;
        if (it != g_looks.end() && it->second.featuresChanged)
        {
            player->SetUInt32Value(PLAYER_BYTES, it->second.realBytes);
            player->SetByteValue(PLAYER_BYTES_2, 0, it->second.realFacial);
        }
        if (it != g_looks.end())
        {
            fakeLang = it->second.fakeLangSpell;
            g_looks.erase(it);
        }
        // UNIT_FIELD_BYTES_0 holds the gender of the model that is shown; the real gender is kept in PLAYER_BYTES_3 (what the core saves)
        player->SetByteValue(UNIT_FIELD_BYTES_0, 2, player->GetByteValue(PLAYER_BYTES_3, 0));
        // and its first byte is the race the CLIENT uses to pick the skin / face / hair textures; the server logic and the save use m_race / m_realRace instead
        player->SetByteValue(UNIT_FIELD_BYTES_0, 0, player->getRace());
        player->InitDisplayIds();
        ScheduleClientLanguage(player, fakeLang, 0);          // the client forgets the borrowed language (a moment after the race byte is back)
        ScheduleReputationRefresh(player);                    // and works out your standings / NPC colors again
    }

    static bool HandleChangeRace(ChatHandler* handler, Optional<std::vector<std::string_view>> maybeArgs)
    {
        std::vector<std::string_view> args = maybeArgs ? std::move(*maybeArgs) : std::vector<std::string_view>{};   // zero arguments are allowed (a plain std::vector argument must have at least one)
        return WardrobeChangeFlag(handler, args, AT_LOGIN_CHANGE_RACE, "race", "Wardrobe.ChangeRace");
    }

    static bool HandleChangeFaction(ChatHandler* handler, Optional<std::vector<std::string_view>> maybeArgs)
    {
        std::vector<std::string_view> args = maybeArgs ? std::move(*maybeArgs) : std::vector<std::string_view>{};   // zero arguments are allowed (a plain std::vector argument must have at least one)
        return WardrobeChangeFlag(handler, args, AT_LOGIN_CHANGE_FACTION, "faction", "Wardrobe.ChangeFaction");
    }

    static bool HandleChangeName(ChatHandler* handler, Optional<std::vector<std::string_view>> maybeArgs)
    {
        std::vector<std::string_view> args = maybeArgs ? std::move(*maybeArgs) : std::vector<std::string_view>{};   // zero arguments are allowed (a plain std::vector argument must have at least one)
        return WardrobeChangeFlag(handler, args, AT_LOGIN_RENAME, "name", "Wardrobe.ChangeName");
    }

    static bool HandleLook(ChatHandler* handler, Optional<std::vector<std::string_view>> maybeArgs)
    {
        std::vector<std::string_view> args = maybeArgs ? std::move(*maybeArgs) : std::vector<std::string_view>{};   // zero arguments are allowed (a plain std::vector argument must have at least one)
        Player* player = handler->GetSession() ? handler->GetSession()->GetPlayer() : nullptr;
        if (!player)
            return false;
        if (!sConfigMgr->GetOption<bool>("Wardrobe.Look.Enable", false))
        {
            handler->SendSysMessage("Changing your look (.wardrobe) is switched off on this server.");
            return true;
        }
        if (args.empty())                   // plain .wardrobe is the same as .wardrobe help
        {
            Help(handler);
            return true;
        }

        std::vector<std::string> words;
        for (std::string_view a : args)
            words.push_back(Lower(std::string(a)));

        // two-word names of a part: "facial hair" -> facialhair, "hair color" -> haircolor, "hair style" -> hair (so ".wardrobe facial hair 2" works like ".wardrobe beard 2")
        if (words.size() >= 2 && words[0] == "facial" && words[1] == "hair")
            words.erase(words.begin() + 1), words[0] = "facialhair";
        else if (words.size() >= 2 && words[0] == "hair" && words[1] == "color")
            words.erase(words.begin() + 1), words[0] = "haircolor";
        else if (words.size() >= 2 && words[0] == "hair" && (words[1] == "style" || words[1] == "styles"))
            words.erase(words.begin() + 1);

        if (words[0] == "help" || words[0] == "?" || words[0] == "-h" || words[0] == "--help")
        {
            Help(handler);
            return true;
        }

        if (words[0] == "info" || words[0] == "show" || words[0] == "status" || words[0] == "settings")
        {
            Info(handler, player);
            return true;
        }

        // a real transformation, a mount or a shapeshift owns the model right now
        // (a "shapeshift form" in the core also covers warrior stances, death knight presences, Shadowform and stealth, which do NOT change the model: only block when the
        // shown model really differs from the native one, which is what a mount, a druid / shaman form or a transformation does)
        if (words[0] != "reset" && (player->IsMounted() || player->GetDisplayId() != player->GetNativeDisplayId()))
        {
            handler->SendSysMessage("Dismount, leave your shapeshift form (cat, bear, moonkin ...) and cancel any transformation first, then try again.");
            handler->SetSentErrorMessage(true);
            return false;
        }

        if (words[0] == "reset")
        {
            if (auto active = g_looks.find(player->GetGUID()); active != g_looks.end() && active->second.fakeLangSpell && LockedOut(handler, player))
                return false;
            ResetAll(player);
            g_lastChangeMs[player->GetGUID()] = NowMs();
            handler->SendSysMessage("You look like yourself again.");
            return true;
        }

        if (!sConfigMgr->GetOption<bool>("Wardrobe.AllowInBattleground", false) && (player->InBattleground() || player->InArena()))
        {
            handler->SendSysMessage("You cannot change your look in a battleground or arena. (.wardrobe reset still works.)");
            handler->SetSentErrorMessage(true);
            return false;
        }

        uint8 const realRace = player->getRace(true);
        uint8 const realGender = player->GetByteValue(PLAYER_BYTES_3, 0);
        Look& look = g_looks[player->GetGUID()];
        if (!look.shownRace)
        {
            look.shownRace = realRace;
            look.shownGender = realGender;
        }

        uint32 cost = sConfigMgr->GetOption<uint32>("Wardrobe.Cost", 0);

        // ------------------------------------------------------------ hair, color, face, skin, beard, random
        std::string const& part = words[0];
        bool const isPart = part == "hair" || part == "color" || part == "haircolor" || part == "face" || part == "skin" || part == "beard" || part == "facialhair" || part == "facial" || part == "random";
        if (isPart)
        {
            uint8 const race = look.shownRace, gender = look.shownGender;
            Features f = Current(player);
            bool const hasNumber = words.size() > 1 && std::all_of(words[1].begin(), words[1].end(), [](unsigned char c) { return std::isdigit(c); });
            uint32 const wanted = hasNumber ? uint32(std::stoul(words[1])) : 0;
            auto const skins = Sections(race, gender, SECTION_TYPE_SKIN);
            auto const faces = Sections(race, gender, SECTION_TYPE_FACE);
            auto const hairs = Sections(race, gender, SECTION_TYPE_HAIR);
            auto const beards = Sections(race, gender, SECTION_TYPE_FACIAL_HAIR);
            auto const fail = [&](char const* what, std::vector<uint8> const& valid)
            {
                handler->PSendSysMessage("That {} number is not available for this look. Valid: {}.", what, List(valid));
                handler->SetSentErrorMessage(true);
                if (!look.featuresChanged && look.shownRace == realRace && look.shownGender == realGender)
                    g_looks.erase(player->GetGUID());   // nothing was changed: forget the entry made above
                return false;
            };

            if (part == "random")
                f = RandomFeatures(race, gender);
            else if (part == "skin")
            {
                auto const valid = Values(skins, false, [](CharSectionsEntry const*) { return true; });
                uint8 const v = hasNumber ? uint8(wanted) : Random(valid);
                if (!Has(valid, v) || wanted > 255)
                    return fail("skin", valid);
                f.skin = v;
                auto const okFaces = Values(faces, true, [&](CharSectionsEntry const* e) { return e->ColorIndex == f.skin; });
                if (!Has(okFaces, f.face))
                    f.face = Random(okFaces);
            }
            else if (part == "face")
            {
                auto const valid = Values(faces, true, [&](CharSectionsEntry const* e) { return e->ColorIndex == f.skin; });
                uint8 const v = hasNumber ? uint8(wanted) : Random(valid);
                if (!Has(valid, v) || wanted > 255)
                    return fail("face", valid);
                f.face = v;
            }
            else if (part == "hair")
            {
                auto const valid = Values(hairs, true, [](CharSectionsEntry const*) { return true; });
                uint8 const v = hasNumber ? uint8(wanted) : Random(valid);
                if (!Has(valid, v) || wanted > 255)
                    return fail("hair style", valid);
                f.hair = v;
                auto const colors = Values(hairs, false, [&](CharSectionsEntry const* e) { return e->VariationIndex == f.hair; });
                if (!Has(colors, f.color))
                    f.color = Random(colors);
            }
            else if (part == "color" || part == "haircolor")
            {
                auto const valid = Values(hairs, false, [&](CharSectionsEntry const* e) { return e->VariationIndex == f.hair; });
                uint8 const v = hasNumber ? uint8(wanted) : Random(valid);
                if (!Has(valid, v) || wanted > 255)
                    return fail("hair color", valid);
                f.color = v;
            }
            else   // beard / facial hair (".wardrobe beard", ".wardrobe facialhair", ".wardrobe facial", ".wardrobe facial hair")
            {
                auto const valid = Values(beards, true, [](CharSectionsEntry const*) { return true; });
                uint8 const v = hasNumber ? uint8(wanted) : Random(valid);
                if (!Has(valid, v) || wanted > 255)
                    return fail("facial hair", valid);
                f.facial = v;
            }

            if (cost && !player->HasEnoughMoney(cost))
            {
                handler->PSendSysMessage("That costs {} copper.", cost);
                handler->SetSentErrorMessage(true);
                return false;
            }
            if (cost)
                player->ModifyMoney(-int32(cost));
            Put(player, look, f);
            handler->PSendSysMessage("Done: skin {}, face {}, hair {} (color {}), facial hair {}. It lasts until you log out; .wardrobe reset puts it back.", f.skin, f.face, f.hair, f.color, f.facial);
            return true;
        }

        // ------------------------------------------------------------ race and / or gender, with optional numbers: .wardrobe night elf female 1 2 3 4
        // The numbers are, in this order: skin, face, hair style, hair color, facial hair (as many as you give; the rest stays / is random).
        std::string raceWord;
        int gender = -1;                                            // -1 = keep the gender you look like now
        std::vector<uint32> nums;
        for (std::string const& w : words)
        {
            if (w == "male" || w == "m")            gender = GENDER_MALE;
            else if (w == "female" || w == "f")     gender = GENDER_FEMALE;
            else if (std::all_of(w.begin(), w.end(), [](unsigned char c) { return std::isdigit(c); }))
                nums.push_back(w.size() > 4 ? 9999u : uint32(std::stoul(w)));
            else                                    raceWord += w;
        }
        auto forget = [&]()      // nothing was changed: forget the entry made above
        {
            if (!look.featuresChanged && look.shownRace == realRace && look.shownGender == realGender)
                g_looks.erase(player->GetGUID());
        };

        uint8 race = look.shownRace;                                // no race word: keep the race you look like now
        char const* raceShown = nullptr;
        if (!raceWord.empty())
        {
            RaceName const* found = nullptr;
            for (RaceName const& r : RACES)
                if (raceWord == r.word)
                {
                    found = &r;
                    break;
                }
            if (!found)
            {
                handler->PSendSysMessage("'{}' is not a race I know.", raceWord);
                Usage(handler);
                handler->SetSentErrorMessage(true);
                forget();
                return false;
            }
            race = found->race;
            raceShown = found->shown;
        }
        if (!raceShown)
            for (RaceName const& r : RACES)
                if (r.race == race)
                {
                    raceShown = r.shown;
                    break;
                }

        if (!sConfigMgr->GetOption<bool>("Wardrobe.AllowOppositeFaction", true) && Player::TeamIdForRace(race) != Player::TeamIdForRace(realRace))
        {
            handler->SendSysMessage("You can only look like a race of your own faction here.");
            handler->SetSentErrorMessage(true);
            forget();
            return false;
        }

        uint8 const useGender = gender >= 0 ? uint8(gender) : look.shownGender;
        ChrRacesEntry const* entry = sChrRacesStore.LookupEntry(race);
        uint32 const model = entry ? (useGender == GENDER_FEMALE ? entry->model_f : entry->model_m) : 0;
        if (!model)
        {
            handler->SendSysMessage("That look is not available.");
            handler->SetSentErrorMessage(true);
            forget();
            return false;
        }

        bool const sameAsReal = race == realRace && useGender == realGender;
        bool const sameAsShown = race == look.shownRace && useGender == look.shownGender;
        if (!sameAsShown && LockedOut(handler, player))      // the race / gender look changes: wait for the client to catch up with the last one
        {
            forget();
            return false;
        }

        // the features: a random valid set when the model changes, otherwise what you have now; then the numbers given
        Features f = sameAsShown ? Current(player) : RandomFeatures(race, useGender);
        if (sameAsReal && !sameAsShown)
            f = RandomFeatures(race, useGender);
        if (!nums.empty())
        {
            if (nums.size() > 5)
            {
                handler->SendSysMessage("At most 5 numbers: skin, face, hair style, hair color, facial hair (in that order).");
                handler->SetSentErrorMessage(true);
                forget();
                return false;
            }
            auto const skins = Sections(race, useGender, SECTION_TYPE_SKIN);
            auto const faces = Sections(race, useGender, SECTION_TYPE_FACE);
            auto const hairs = Sections(race, useGender, SECTION_TYPE_HAIR);
            auto const beards = Sections(race, useGender, SECTION_TYPE_FACIAL_HAIR);
            auto const reject = [&](char const* what, uint32 got, std::vector<uint8> const& valid)
            {
                handler->PSendSysMessage("{} {} is not available for {} {}. Valid: {}.", what, got, useGender == GENDER_FEMALE ? "a female" : "a male", raceShown, List(valid));
                handler->SetSentErrorMessage(true);
                forget();
                return false;
            };
            // 1 skin
            auto const skinOk = Values(skins, false, [](CharSectionsEntry const*) { return true; });
            if (!Has(skinOk, uint8(nums[0])) || nums[0] > 255)
                return reject("Skin", nums[0], skinOk);
            f.skin = uint8(nums[0]);
            auto faceOk = Values(faces, true, [&](CharSectionsEntry const* e) { return e->ColorIndex == f.skin; });
            if (!Has(faceOk, f.face))
                f.face = Random(faceOk);
            // 2 face (valid for that skin)
            if (nums.size() >= 2)
            {
                if (!Has(faceOk, uint8(nums[1])) || nums[1] > 255)
                    return reject("Face", nums[1], faceOk);
                f.face = uint8(nums[1]);
            }
            // 3 hair style
            if (nums.size() >= 3)
            {
                auto const styleOk = Values(hairs, true, [](CharSectionsEntry const*) { return true; });
                if (!Has(styleOk, uint8(nums[2])) || nums[2] > 255)
                    return reject("Hair style", nums[2], styleOk);
                f.hair = uint8(nums[2]);
            }
            // 4 hair color (valid for that style)
            auto colorOk = Values(hairs, false, [&](CharSectionsEntry const* e) { return e->VariationIndex == f.hair; });
            if (!Has(colorOk, f.color))
                f.color = Random(colorOk);
            if (nums.size() >= 4)
            {
                if (!Has(colorOk, uint8(nums[3])) || nums[3] > 255)
                    return reject("Hair color", nums[3], colorOk);
                f.color = uint8(nums[3]);
            }
            // 5 facial hair
            if (nums.size() >= 5)
            {
                auto const beardOk = Values(beards, true, [](CharSectionsEntry const*) { return true; });
                if (!Has(beardOk, uint8(nums[4])) || nums[4] > 255)
                    return reject("Facial hair", nums[4], beardOk);
                f.facial = uint8(nums[4]);
            }
        }

        if (cost && !player->HasEnoughMoney(cost))
        {
            handler->PSendSysMessage("That costs {} copper ({} gold).", cost, cost / 10000);
            handler->SetSentErrorMessage(true);
            forget();
            return false;
        }
        if (cost)
            player->ModifyMoney(-int32(cost));

        if (sameAsReal && nums.empty())
        {
            ResetAll(player);               // that is simply your real look
            if (!sameAsShown)
                g_lastChangeMs[player->GetGUID()] = NowMs();
            handler->SendSysMessage("You look like yourself again.");
            return true;
        }
        if (sameAsReal)                     // your real race and gender, but with the numbers given
        {
            ResetAll(player);
            Look& again = g_looks[player->GetGUID()];
            again.shownRace = realRace;
            again.shownGender = realGender;
            Put(player, again, f);
            if (!sameAsShown)
                g_lastChangeMs[player->GetGUID()] = NowMs();
            handler->PSendSysMessage("Done: skin {}, face {}, hair {} (color {}), facial hair {}. It lasts until you log out; .wardrobe reset puts it back.", f.skin, f.face, f.hair, f.color, f.facial);
            return true;
        }

        if (!sameAsShown)
        {
            look.shownRace = race;
            look.shownGender = useGender;
            // the native display too: that is what the game puts back after a mount or a shapeshift
            player->SetNativeDisplayId(model);
            player->SetDisplayId(model);
            // the client picks skin / face / hair textures by the race in UNIT_FIELD_BYTES_0 (byte 0), not by the model: without this it kept drawing the real race's skin
            // on the new model (found in the first in-game test). Only creatures read this byte on the server; a player's race for spells, factions and the save is m_race / m_realRace.
            player->SetByteValue(UNIT_FIELD_BYTES_0, 0, race);
            SyncClientLanguage(player, look);
            ++look.fixToken;                            // a running faction-display sequence of the previous look must not touch this one
            if (Player::TeamIdForRace(race) == Player::TeamIdForRace(realRace))
                ScheduleReputationRefresh(player);      // back to a race of your own faction: the standings are worked out right again. NEVER for the other faction: the client
                                                        // computes them from the race value whenever it receives this list, so sending it then would make them wrong at once
        }
        Put(player, look, f);
        if (!sameAsShown)
            g_lastChangeMs[player->GetGUID()] = NowMs();        // only a race / gender change needs the wait
        if (nums.empty())
            handler->PSendSysMessage("You now look like a {} {} with random hair. It lasts until you log out; .wardrobe hair / color / face / skin / beard / random change the details, .wardrobe reset puts it back.",
                useGender == GENDER_FEMALE ? "female" : "male", raceShown);
        else
            handler->PSendSysMessage("You now look like a {} {}: skin {}, face {}, hair {} (color {}), facial hair {}. It lasts until you log out; .wardrobe reset puts it back.",
                useGender == GENDER_FEMALE ? "female" : "male", raceShown, f.skin, f.face, f.hair, f.color, f.facial);
        return true;
    }
};

// .wardrobe info: the numbers of the look you have now (and the real ones when they differ), with the valid choices for this race and gender
void Info(ChatHandler* handler, Player* player)
{
    uint8 const realRace = player->getRace(true);
    uint8 const realGender = player->GetByteValue(PLAYER_BYTES_3, 0);
    uint8 shownRace = realRace, shownGender = realGender;
    Look const* look = nullptr;
    if (auto it = g_looks.find(player->GetGUID()); it != g_looks.end())
    {
        look = &it->second;
        if (look->shownRace)
        {
            shownRace = look->shownRace;
            shownGender = look->shownGender;
        }
    }
    auto raceName = [](uint8 race) -> char const*
    {
        for (RaceName const& r : RACES)
            if (r.race == race)
                return r.shown;
        return "?";
    };
    auto genderName = [](uint8 g) { return g == GENDER_FEMALE ? "female" : "male"; };

    Features const f = Current(player);
    bool const changedModel = shownRace != realRace || shownGender != realGender;
    bool const changedFeatures = look && look->featuresChanged;
    if (changedModel || changedFeatures)
        handler->PSendSysMessage("You look like a {} {} (really: a {} {}). It lasts until you log out; .wardrobe reset puts it back.", genderName(shownGender), raceName(shownRace),
            genderName(realGender), raceName(realRace));
    else
        handler->PSendSysMessage("You look like yourself: a {} {}.", genderName(realGender), raceName(realRace));

    handler->PSendSysMessage("Now: skin {}, face {}, hair style {}, hair color {}, facial hair {}.", f.skin, f.face, f.hair, f.color, f.facial);
    if (changedFeatures)
        handler->PSendSysMessage("Real: skin {}, face {}, hair style {}, hair color {}, facial hair {}.", look->realBytes & 0xFF, (look->realBytes >> 8) & 0xFF,
            (look->realBytes >> 16) & 0xFF, (look->realBytes >> 24) & 0xFF, look->realFacial);

    auto const skins = Sections(shownRace, shownGender, SECTION_TYPE_SKIN);
    auto const faces = Sections(shownRace, shownGender, SECTION_TYPE_FACE);
    auto const hairs = Sections(shownRace, shownGender, SECTION_TYPE_HAIR);
    auto const beards = Sections(shownRace, shownGender, SECTION_TYPE_FACIAL_HAIR);
    handler->PSendSysMessage("Valid for this look: skin {} | face {} (for this skin) | hair style {} | hair color {} (for this style) | facial hair {}",
        List(Values(skins, false, [](CharSectionsEntry const*) { return true; })),
        List(Values(faces, true, [&](CharSectionsEntry const* e) { return e->ColorIndex == f.skin; })),
        List(Values(hairs, true, [](CharSectionsEntry const*) { return true; })),
        List(Values(hairs, false, [&](CharSectionsEntry const* e) { return e->VariationIndex == f.hair; })),
        List(Values(beards, true, [](CharSectionsEntry const*) { return true; })));
}

// .changerace / .changefaction / .changename: the same thing the GM commands `.character changerace` / `changefaction` / `rename` do, for yourself.
// They set the character's "at login" flag (AT_LOGIN_CHANGE_RACE / AT_LOGIN_CHANGE_FACTION). Nothing changes now: after you log out to the CHARACTER SELECTION
// screen the game offers the change there (you choose the new race, name and looks, and confirm in that dialog). The core does the real work and its own checks
// (guild leader, arena teams, items, reputation, quests ...) when you accept. `cancel` takes the flag away again.
bool WardrobeChangeFlag(ChatHandler* handler, std::vector<std::string_view> const& rest, AtLoginFlags flag, char const* what, std::string const& key)
{
    Player* player = handler->GetSession() ? handler->GetSession()->GetPlayer() : nullptr;
    if (!player)
        return false;
    std::string const cmd = std::string(".change") + what;
    if (!sConfigMgr->GetOption<bool>(key + ".Enable", false))
    {
        handler->PSendSysMessage("A {} change is not offered on this server.", what);
        return true;
    }

    std::string const word = rest.empty() ? "" : Lower(std::string(rest[0]));
    if (word == "cancel")
    {
        if (!player->HasAtLoginFlag(flag))
        {
            handler->PSendSysMessage("You have no {} change waiting.", what);
            return true;
        }
        player->RemoveAtLoginFlag(flag, true);
        handler->PSendSysMessage("Your {} change was cancelled.", what);
        return true;
    }
    if (!word.empty())
    {
        handler->PSendSysMessage("Usage: {}   (offers the {} change at the character selection screen)   or   {} cancel", cmd, what, cmd);
        return true;
    }
    if (player->HasAtLoginFlag(flag))
    {
        handler->PSendSysMessage("Your {} change is already waiting: log out to the character selection screen. ({} cancel withdraws it.)", what, cmd);
        return true;
    }

    uint32 const cost = sConfigMgr->GetOption<uint32>(key + ".Cost", 0);
    if (cost && !player->HasEnoughMoney(cost))
    {
        handler->PSendSysMessage("A {} change costs {} copper ({} gold).", what, cost, cost / 10000);
        handler->SetSentErrorMessage(true);
        return false;
    }
    if (cost)
        player->ModifyMoney(-int32(cost));

    WardrobeCommand::ResetAll(player);            // a temporary look would only confuse the selection screen
    player->SetAtLoginFlag(flag);
    CharacterDatabasePreparedStatement* stmt = CharacterDatabase.GetPreparedStatement(CHAR_UPD_ADD_AT_LOGIN_FLAG);   // kept even if the server stops before the next save
    stmt->SetData(0, uint16(flag));
    stmt->SetData(1, player->GetGUID().GetCounter());
    CharacterDatabase.Execute(stmt);

    handler->PSendSysMessage("Your {} change is ready. Log out to the CHARACTER SELECTION screen (not just quit): the game will offer the change there and you confirm it in that dialog. {} cancel withdraws it.", what, cmd);
    if (cost)
        handler->PSendSysMessage("{} copper was charged; it is not refunded if you cancel.", cost);
    return true;
}

// keeps the DATABASE clean: the hair fields are saved by the core, so the real ones are put in for every save and the chosen look comes back a moment later
class WardrobePlayerScript : public PlayerScript
{
public:
    WardrobePlayerScript() : PlayerScript("WardrobePlayerScript", { PLAYERHOOK_ON_SAVE, PLAYERHOOK_ON_LOGOUT, PLAYERHOOK_CAN_SPEAK_UNLEARNED_LANGUAGE, PLAYERHOOK_ON_BEFORE_SEND_CHAT_MESSAGE, PLAYERHOOK_ON_SEND_INITIAL_PACKETS_BEFORE_ADD_TO_MAP }) { }

    // MAP CHANGES. Entering an instance, a battleground or another continent makes the core send the client its whole spell list again (SendInitialSpells, called by
    // SendInitialPacketsBeforeAddToMap), which wipes the borrowed language (it was only ever a client-side "learned" packet) while the race byte still says "other faction":
    // the player could not speak any more (seen when entering an instance). This hook runs right after that list was sent: give the language back
    // at once, and once more a moment later (the client is still loading the new map).
    void OnPlayerSendInitialPacketsBeforeAddToMap(Player* player, WorldPacket& /*data*/) override
    {
        auto it = g_looks.find(player->GetGUID());
        if (it == g_looks.end() || !it->second.fakeLangSpell)
            return;
        uint32 const spell = it->second.fakeLangSpell;
        player->SendLearnPacket(spell, true);
        ScheduleClientLanguage(player, 0, spell);
        ScheduleFactionDisplayFix(player, it->second);      // and your true faction's standings / NPC colors (the client counted them with the look's race)
    }

    // While the look is a race of the OTHER faction the client sends in that faction's language (see SyncClientLanguage): let it pass here ...
    static bool LooksLikeAnotherFaction(Player* player)
    {
        auto it = g_looks.find(player->GetGUID());
        return it != g_looks.end() && it->second.shownRace && Player::TeamIdForRace(it->second.shownRace) != Player::TeamIdForRace(player->getRace(true));
    }

    bool OnPlayerCanSpeakUnlearnedLanguage(Player* player, uint32 /*type*/, uint32 /*lang*/) override
    {
        return LooksLikeAnotherFaction(player);
    }

    // ... and (this runs later in HandleMessagechatOpcode) send it in the language the character really speaks, so nobody sees gibberish and faction chat stays as it is
    void OnPlayerBeforeSendChatMessage(Player* player, uint32& /*type*/, uint32& lang, std::string& /*msg*/) override
    {
        if (!LooksLikeAnotherFaction(player))
            return;
        LanguageDesc const* desc = GetLanguageDescByID(lang);
        if (desc && desc->skill_id && !player->HasSkill(desc->skill_id))      // a language the character does not know: the one of the look
            lang = Player::TeamIdForRace(player->getRace(true)) == TEAM_ALLIANCE ? uint32(LANG_COMMON) : uint32(LANG_ORCISH);
    }

    void OnPlayerSave(Player* player) override
    {
        auto it = g_looks.find(player->GetGUID());
        if (it == g_looks.end() || !it->second.featuresChanged || it->second.swapped)
            return;
        Look& look = it->second;
        look.lookBytes = player->GetUInt32Value(PLAYER_BYTES);
        look.lookFacial = player->GetByteValue(PLAYER_BYTES_2, 0);
        look.swapped = true;
        player->SetUInt32Value(PLAYER_BYTES, look.realBytes);
        player->SetByteValue(PLAYER_BYTES_2, 0, look.realFacial);

        ObjectGuid const guid = player->GetGUID();
        player->m_Events.AddEventAtOffset([guid]()
        {
            Player* p = ObjectAccessor::FindPlayer(guid);
            auto found = g_looks.find(guid);
            if (!p || found == g_looks.end() || !found->second.swapped)
                return;                                              // logged out, reset, or a newer look replaced it meanwhile
            found->second.swapped = false;
            p->SetUInt32Value(PLAYER_BYTES, found->second.lookBytes);
            p->SetByteValue(PLAYER_BYTES_2, 0, found->second.lookFacial);
        }, Milliseconds(1));
    }

    void OnPlayerLogout(Player* player) override
    {
        g_looks.erase(player->GetGUID());   // the final save already ran (with the real values)
        g_lastChangeMs.erase(player->GetGUID());
    }
};

// FORMS FOLLOW THE LOOK. The core picks a druid's cat / bear / travel ... model from a table keyed by form, race, gender and the skin
// or hair color (ObjectMgr::GetModelForShapeshift), using the player's REAL race, so a look never reached the forms. When a form is entered while a look of another race
// is active, the same table is asked again with the race (and team) of the look and the display is replaced. Only models the table chose are replaced (the core's own
// answer for the real race must be what is being set); hardcoded models are left alone. Leaving the form restores the native display, which is the look.
class WardrobeUnitScript : public UnitScript
{
public:
    WardrobeUnitScript() : UnitScript("WardrobeUnitScript", true, { UNITHOOK_ON_DISPLAYID_CHANGE }) { }

    void OnDisplayIdChange(Unit* unit, uint32 displayId) override
    {
        Player* player = unit->ToPlayer();
        if (!player)
            return;
        ShapeshiftForm const form = player->GetShapeshiftForm();
        if (form == FORM_NONE)
            return;
        auto it = g_looks.find(player->GetGUID());
        if (it == g_looks.end() || !it->second.shownRace || it->second.shownRace == player->getRace(true))
            return;

        // only a model the table picked for the real race: that is what the core is setting right now
        uint32 const realModel = sObjectMgr->GetModelForShapeshift(form, player);
        if (!realModel || realModel != displayId)
            return;

        // ask the same table with the race and team of the look (set only for this call, on the world thread)
        uint8 const savedRace = player->getRace();
        TeamId const savedTeam = player->GetTeamId();
        player->setRace(it->second.shownRace);
        player->setTeamId(Player::TeamIdForRace(it->second.shownRace));
        uint32 const lookModel = sObjectMgr->GetModelForShapeshift(form, player);
        player->setRace(savedRace);
        player->setTeamId(savedTeam);

        if (lookModel && lookModel != displayId)
            player->SetDisplayId(lookModel);        // comes back into this function: the model is no longer the real race's, so it stops there
    }
};

void AddWardrobeScripts()
{
    new WardrobeCommand();
    new WardrobePlayerScript();
    new WardrobeUnitScript();
}
