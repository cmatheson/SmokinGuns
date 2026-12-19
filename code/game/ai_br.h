/*
===========================================================================
Bank Robbery objectives for bots, see ai_br.c

Released under the GNU General Public License, version 2 or later.
===========================================================================
*/

extern vmCvar_t bot_br_objectives;

qboolean BotBR_LongTermGoal(bot_state_t *bs, bot_goal_t *goal);
void BotBR_Actions(bot_state_t *bs);
qboolean BotBR_HitBreakable(bot_state_t *bs, int entnum);
qboolean BotBR_Hidden(bot_state_t *bs);
int BotBR_WantsToRetreat(bot_state_t *bs);
int BotBR_WantsToChase(bot_state_t *bs);
void BotBR_RegisterCvars(void);
void BotBR_UpdateCvars(void);
