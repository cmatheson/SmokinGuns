# Bank Robbery bots: maps still to fix

With the defenders hiding (`+set bot_br_hide 1`), robber bots rob the bank
on every Bank Robbery map except these. Their names carry "(bots broken)"
in the map list (`ui_brokenBotMaps` in `code/ui/ui_gameinfo.c`); take a
map off that list once its bots work.

| Map | What goes wrong |
|---|---|
| br_alamo_2 | The safe is in a cellar under a trapdoor. Robbers get in and blow it now and then, but often die to their own dynamite and can't climb the ladder back out. |
| br_backwater | Big map: robbers reach the gold late in the 2 minute round and run out of time on the way out. |
| br_cobber | The outer wooden door is breached first and the route to the safe goes the long way round; the gold comes too late to escape. |
| br_lake | The vault sits in a pit the bot map has no way out of; it needs a jump or ladder out. |
| br_train | The safe stands on a counter and the thrown dynamite clips its edge; it needs a stick cooked and lobbed from further back. |

Test a map robbers-only with:

    scripts/bot-arena.py --rounds 4 --games 1 --timescale 50 --maps br_lake -- +set bot_br_policy 0 +set bot_br_hide 1

`+set bot_br_debug 2` (or 3) logs what the robbers are doing.
