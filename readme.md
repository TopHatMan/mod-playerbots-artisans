# mod-playerbot-artisans

Makes crafter bots act like part of the world: they periodically advertise their
trade in Trade (and optionally General) chat, naming **real recipes they actually
know** — e.g.

```
[Trade] Enchanter (300) LFW - [Enchant Weapon - Crusader], [Enchant Cloak - Greater Resistance]. Whisper me for enchants!
[Trade] Alchemist (285) LFW - [Greater Arcane Elixir], [Elixir of the Mongoose]. Whisper me for potions/transmutes!
```

## Why it's already level-appropriate

You don't need a "bots grind their profession" system — the playerbot factory
already sets each bot's skill to `level * 5` (so a level-20 bot is at 100, a
level-60 at 300) and re-runs as bots level. This module reads each bot's
**learned recipes** and current skill straight from its spellbook, so:

- a low-level bot advertises only the cheap recipes it actually knows,
- a 300 bot advertises its best recipes (ads are sorted by recipe difficulty),
- nothing is hardcoded per level — it's all driven by what the bot really has.

Enchanters advertise enchant names; crafters advertise the item they produce.

## Coordination

Ships the shared `BotActivityRegistry.h` (identical to the copy in the dungeon-sim
/ world-pvp mods). A bot that's reserved — in a dungeon run, a raid sim, or a
world-PvP event — won't post ads, so it never looks like it's in two places at
once. Bots in combat or inside instances are skipped too.

## Install

1. Drop the module in `Z:\ac\modules\mod-playerbot-artisans`.
2. Make sure `src/BotActivityRegistry.h` is byte-identical to the copies in the
   other two mods (it is as shipped).
3. Configure `conf/mod_playerbot_artisans.conf.dist` (tick rate, channels, per-bot
   cooldown, min skill).
4. Rebuild.

## Scope / next steps

This is the **advertising** layer — the visible, alive-world part. It does not
itself fulfil orders; that's the next piece and it's a design choice:

- **Redemption** — a player takes a bot up on its ad. Playerbots already has the
  craft (`SetCraftAction`, `GetCraftFee`) and trade actions, so the cleanest path
  is whisper/trade → bot crafts with the player's mats + a fee → trades it back.
  (Enchant-application to a player's item and transmute-on-request are the fiddly
  cases.)
- The auction house is intentionally left alone — AHBot already populates it.

Config keys: `PlayerbotArtisans.Enable`, `TickSeconds`, `AdsPerTick`, `MinSkill`,
`AdvertiseCount`, `PerBotCooldownSeconds`, `UseTradeChannel`, `UseGeneralChannel`.