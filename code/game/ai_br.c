/*
===========================================================================
Bank Robbery objectives for bots.

Robbers break into a vault with dynamite, take the gold and carry it to
an escape point; defenders guard the vaults and the escape points and
close in on the gold when it moves. Every bot also runs from dynamite
about to go off. This layer only picks where a bot should go and handles
the breach and the running; fighting stays with the generic AI nodes.

Released under the GNU General Public License, version 2 or later.
===========================================================================
*/

#include "g_local.h"
#include "../botlib/botlib.h"
#include "../botlib/be_aas.h"
#include "../botlib/be_ea.h"
#include "../botlib/be_ai_char.h"
#include "../botlib/be_ai_chat.h"
#include "../botlib/be_ai_gen.h"
#include "../botlib/be_ai_goal.h"
#include "../botlib/be_ai_move.h"
#include "../botlib/be_ai_weap.h"
#include "ai_main.h"
#include "ai_dmq3.h"
#include "ai_dmnet.h"
#include "ai_br.h"

vmCvar_t bot_br_objectives;
vmCvar_t bot_br_debug;

extern bot_state_t *botstates[MAX_CLIENTS];

#define BR_MAX_VAULTS	4
#define BR_MAX_DOORS	8
#define BR_MAX_ESCAPES	8

// how far from the gold a dynamite-only breakable still counts as its door
#define BR_DOOR_RADIUS	450.0f
// a breacher drops the dynamite from at most this far from the door's
// surface; a throw from further bounces back off the door
#define BR_THROW_RANGE	90.0f
// distance of the spot a breacher walks to in front of a door
#define BR_STAND_DIST	36.0f
// the blast reaches about 250 units
#define BR_SAFE_DIST	380.0f

typedef struct {
	int		money;					// the gold's entity at map start
	vec3_t	origin;
	int		doors[BR_MAX_DOORS];
	int		numDoors;
} brVault_t;

typedef struct {
	vec3_t	mins, maxs;
	vec3_t	point;					// a reachable spot inside the trigger
	int		area;
} brEscape_t;

static struct {
	qboolean	valid;
	int			levelStart;			// level.startTime the data was built for
	int			numVaults;
	brVault_t	vaults[BR_MAX_VAULTS];
	int			numEscapes;
	brEscape_t	escapes[BR_MAX_ESCAPES];
} br;

enum {
	BRS_NONE,
	BRS_EQUIP,		// switching to dynamite
	BRS_LIGHT,		// lighting the fuse
	BRS_THROWN,		// backing off until it goes off
	BRS_RELEASE,	// throw pressed, still aiming until the stick leaves the hand
};

/*
==================
Map knowledge
==================
*/

static qboolean BotBR_IsVaultDoor(gentity_t *ent) {
	return ent->inuse && ent->classname && ent->s.weapon == WP_DYNAMITE &&
		!Q_stricmp(ent->classname, "func_breakable");
}

static qboolean BotBR_DoorIntact(int door) {
	gentity_t *ent = &g_entities[door];
	return ent->takedamage && ent->health > 0 && !(ent->flags & EF_BROKEN);
}

static void BotBR_DoorCenter(int door, vec3_t center) {
	gentity_t *ent = &g_entities[door];
	VectorAdd(ent->r.absmin, ent->r.absmax, center);
	VectorScale(center, 0.5f, center);
}

static float BotBR_DistToBox(const vec3_t p, const vec3_t mins, const vec3_t maxs) {
	vec3_t closest;
	int i;

	for (i = 0; i < 3; i++)
		closest[i] = Com_Clamp(mins[i], maxs[i], p[i]);
	return Distance(p, closest);
}

/*
Finds an AAS area for a point that may be inside the floor or floating,
moving it to where a player standing there would be
*/
static int BotBR_PointArea(vec3_t point) {
	trace_t tr;
	vec3_t end;
	int area;

	area = BotPointAreaNum(point);
	if (area)
		return area;

	VectorCopy(point, end);
	end[2] -= 512;
	trap_Trace(&tr, point, NULL, NULL, end, ENTITYNUM_NONE, MASK_PLAYERSOLID);
	if (tr.fraction < 1.0f && !tr.startsolid) {
		VectorCopy(tr.endpos, point);
		point[2] += 24;
		area = BotPointAreaNum(point);
		if (area)
			return area;
	}

	point[2] += 24;
	return BotPointAreaNum(point);
}

static void BotBR_BuildMapKnowledge(void) {
	int i, j;

	memset(&br, 0, sizeof(br));
	br.valid = qtrue;
	br.levelStart = level.startTime;

	for (i = MAX_CLIENTS; i < level.num_entities && br.numVaults < BR_MAX_VAULTS; i++) {
		gentity_t *ent = &g_entities[i];
		brVault_t *vault;

		if (!ent->inuse || !ent->classname || Q_stricmp(ent->classname, "item_money") ||
			(ent->flags & FL_DROPPED_ITEM))
			continue;

		vault = &br.vaults[br.numVaults++];
		vault->money = i;
		VectorCopy(ent->r.currentOrigin, vault->origin);

		for (j = MAX_CLIENTS; j < level.num_entities && vault->numDoors < BR_MAX_DOORS; j++) {
			if (!BotBR_IsVaultDoor(&g_entities[j]))
				continue;
			if (BotBR_DistToBox(vault->origin, g_entities[j].r.absmin, g_entities[j].r.absmax) <
				BR_DOOR_RADIUS)
				vault->doors[vault->numDoors++] = j;
		}
	}

	for (i = MAX_CLIENTS; i < level.num_entities && br.numEscapes < BR_MAX_ESCAPES; i++) {
		gentity_t *ent = &g_entities[i];
		brEscape_t *esc;

		if (!ent->inuse || !ent->classname || Q_stricmp(ent->classname, "trigger_escape"))
			continue;

		esc = &br.escapes[br.numEscapes];
		VectorCopy(ent->r.absmin, esc->mins);
		VectorCopy(ent->r.absmax, esc->maxs);
		VectorAdd(esc->mins, esc->maxs, esc->point);
		VectorScale(esc->point, 0.5f, esc->point);
		esc->point[2] = esc->mins[2] + 32;
		esc->area = BotBR_PointArea(esc->point);
		if (esc->area)
			br.numEscapes++;
	}

	G_Printf("Bank Robbery bots: %d vaults (doors:", br.numVaults);
	for (i = 0; i < br.numVaults; i++)
		G_Printf(" %d", br.vaults[i].numDoors);
	G_Printf("), %d escapes\n", br.numEscapes);
}

static void BotBR_UpdateMapKnowledge(void) {
	if (!br.valid || br.levelStart != level.startTime)
		BotBR_BuildMapKnowledge();
}

/*
==================
Helpers
==================
*/

static qboolean BotBR_IsRobber(bot_state_t *bs) {
	return bs->cur_ps.persistant[PERS_ROBBER] != 0;
}

static qboolean BotBR_ClientAlive(int client) {
	gentity_t *ent = &g_entities[client];
	return ent->inuse && ent->client && ent->client->pers.connected == CON_CONNECTED &&
		ent->client->ps.stats[STAT_HEALTH] > 0 &&
		ent->client->sess.sessionTeam >= TEAM_RED && ent->client->sess.sessionTeam <= TEAM_BLUE;
}

static qboolean BotBR_HasDynamite(playerState_t *ps) {
	return ps->ammo[WP_DYNAMITE] > 0;
}

#define BR_NO_ROUTE	100000

/*
Travel time in hundredths of a second. Without an AAS route (the bot may be
between areas, or the point cut off) it falls back to a distance estimate
that still sorts behind any real route.
*/
static int BotBR_TravelTime(bot_state_t *bs, vec3_t point, int area) {
	int t, from = bs->areanum;

	// mid-jump or on a ledge the current area may have no way out
	if (!from || !trap_AAS_AreaReachability(from))
		from = bs->br_lastArea;
	if (from && area) {
		if (from == area)
			return 1;
		t = trap_AAS_AreaTravelTimeToGoalArea(from, bs->origin, area, TFL_DEFAULT);
		if (t > 0)
			return t;
	}
	return BR_NO_ROUTE + (int)Distance(bs->origin, point);
}

static qboolean BotBR_SetGoal(bot_goal_t *goal, vec3_t point, int entitynum) {
	vec3_t p;
	int area;

	VectorCopy(point, p);
	area = BotBR_PointArea(p);
	if (!area)
		return qfalse;

	memset(goal, 0, sizeof(*goal));
	VectorCopy(p, goal->origin);
	goal->areanum = area;
	VectorSet(goal->mins, -16, -16, -24);
	VectorSet(goal->maxs, 16, 16, 32);
	goal->entitynum = entitynum;
	return qtrue;
}

// the living client carrying the gold, or -1
static int BotBR_GoldCarrier(void) {
	int i;

	for (i = 0; i < level.maxclients; i++) {
		if (BotBR_ClientAlive(i) && g_entities[i].client->ps.powerups[PW_GOLD])
			return i;
	}
	return -1;
}

// a vault with at least one of its doors blown, or without doors at all
static qboolean BotBR_VaultOpen(brVault_t *vault) {
	int i;

	if (!vault->numDoors)
		return qtrue;
	for (i = 0; i < vault->numDoors; i++) {
		if (!BotBR_DoorIntact(vault->doors[i]))
			return qtrue;
	}
	return qfalse;
}

static brVault_t *BotBR_VaultForMoney(int money) {
	int i;

	for (i = 0; i < br.numVaults; i++) {
		if (br.vaults[i].money == money)
			return &br.vaults[i];
	}
	return NULL;
}

/*
Gold a robber can pick up now: dropped by a carrier, or in an opened vault.
Picks the one with the shortest travel time.
*/
static int BotBR_ReachableGold(bot_state_t *bs, vec3_t origin) {
	int i, best = -1, bestTime = 9999999;

	for (i = MAX_CLIENTS; i < level.num_entities; i++) {
		gentity_t *ent = &g_entities[i];
		brVault_t *vault;
		vec3_t p;
		int t;

		if (!ent->inuse || !ent->classname || Q_stricmp(ent->classname, "item_money") ||
			(ent->r.svFlags & SVF_NOCLIENT) || !ent->r.linked)
			continue;
		vault = BotBR_VaultForMoney(i);
		if (vault && !BotBR_VaultOpen(vault))
			continue;
		VectorCopy(ent->r.currentOrigin, p);
		t = BotBR_TravelTime(bs, p, BotBR_PointArea(p));
		if (t < bestTime) {
			bestTime = t;
			best = i;
			VectorCopy(p, origin);
		}
	}
	return best;
}

static brEscape_t *BotBR_NearestEscape(bot_state_t *bs) {
	int i, bestTime = 9999999;
	brEscape_t *best = NULL;

	for (i = 0; i < br.numEscapes; i++) {
		int t = BotBR_TravelTime(bs, br.escapes[i].point, br.escapes[i].area);
		if (t < bestTime || !best) {
			bestTime = t;
			best = &br.escapes[i];
		}
	}
	return best;
}

// the escape nearest to a point, for defenders cutting off a carrier
static brEscape_t *BotBR_EscapeNearPoint(vec3_t point) {
	int i, area = BotPointAreaNum(point), bestTime = 9999999;
	brEscape_t *best = NULL;

	for (i = 0; i < br.numEscapes; i++) {
		int t = area ? trap_AAS_AreaTravelTimeToGoalArea(area, point, br.escapes[i].area,
			TFL_DEFAULT) : 0;
		if (t <= 0)
			t = (int)Distance(point, br.escapes[i].point);
		if (t < bestTime || !best) {
			bestTime = t;
			best = &br.escapes[i];
		}
	}
	return best;
}

/*
Position of this bot among the living members of its team, so that work
can be shared out the same way by every bot
*/
static int BotBR_TeamOrdinal(bot_state_t *bs, int *count) {
	int i, ordinal = 0, n = 0;
	int team = g_entities[bs->client].client->sess.sessionTeam;

	for (i = 0; i < level.maxclients; i++) {
		if (!BotBR_ClientAlive(i) || g_entities[i].client->sess.sessionTeam != team)
			continue;
		if (i < bs->client)
			ordinal++;
		n++;
	}
	if (count)
		*count = n;
	return ordinal;
}

/*
A point in front of a door, on the side of the given position. Doors are
thin brushes, so the thin axis is the one to step back along.
*/
static void BotBR_DoorFront(int door, vec3_t from, float dist, float lateral, vec3_t out) {
	gentity_t *ent = &g_entities[door];
	vec3_t center, size;
	int thin, side;

	BotBR_DoorCenter(door, center);
	VectorSubtract(ent->r.absmax, ent->r.absmin, size);
	thin = size[0] < size[1] ? 0 : 1;
	side = from[thin] >= center[thin] ? 1 : -1;

	VectorCopy(center, out);
	out[thin] += side * (size[thin] * 0.5f + dist);
	out[!thin] += lateral;
	out[2] = ent->r.absmin[2] + 24;
}

/*
The intact door of a vault that the bot can best get to, with the spot to
throw from in front of it
*/
static int BotBR_DoorToBreach(bot_state_t *bs, brVault_t *vault, vec3_t stand) {
	int i, best = -1, bestTime = 9999999;

	for (i = 0; i < vault->numDoors; i++) {
		int door = vault->doors[i], side, t;
		vec3_t center;

		if (!BotBR_DoorIntact(door))
			continue;
		BotBR_DoorCenter(door, center);
		// try both faces; the one facing the bot's side is usually right,
		// but the vault side can't be reached before the breach
		for (side = 0; side < 2; side++) {
			vec3_t from, p;
			int area;

			VectorCopy(center, from);
			if (side) {
				VectorSubtract(center, bs->origin, from);
				VectorAdd(center, from, from);
			} else {
				VectorCopy(bs->origin, from);
			}
			BotBR_DoorFront(door, from, BR_STAND_DIST, 0, p);
			area = BotBR_PointArea(p);
			t = BotBR_TravelTime(bs, p, area);
			if (t < bestTime && t < BR_NO_ROUTE) {
				bestTime = t;
				best = door;
				VectorCopy(p, stand);
			}
		}
	}
	return best;
}

static brVault_t *BotBR_TargetVault(bot_state_t *bs) {
	int i, bestTime = 9999999;
	brVault_t *best = NULL;

	for (i = 0; i < br.numVaults; i++) {
		brVault_t *v = &br.vaults[i];
		vec3_t p;
		int t;

		VectorCopy(v->origin, p);
		if (BotBR_VaultOpen(v))
			t = BotBR_TravelTime(bs, p, BotBR_PointArea(p));
		else {
			vec3_t stand;
			if (BotBR_DoorToBreach(bs, v, stand) < 0)
				continue;
			t = BotBR_TravelTime(bs, stand, BotBR_PointArea(stand));
		}
		if (t < bestTime || !best) {
			bestTime = t;
			best = v;
		}
	}
	return best;
}

// is a teammate already breaching this door, or is dynamite burning near it?
static qboolean BotBR_DoorBeingBreached(bot_state_t *bs, int door) {
	int i;
	vec3_t center;

	BotBR_DoorCenter(door, center);
	for (i = MAX_CLIENTS; i < level.num_entities; i++) {
		gentity_t *ent = &g_entities[i];
		if (ent->inuse && ent->s.eType == ET_MISSILE && ent->s.weapon == WP_DYNAMITE &&
			Distance(ent->r.currentOrigin, center) < 300)
			return qtrue;
	}
	for (i = 0; i < MAX_CLIENTS; i++) {
		bot_state_t *other = botstates[i];
		if (i == bs->client || !other || !other->inuse)
			continue;
		if (other->br_state != BRS_NONE && other->br_state != BRS_THROWN && other->br_door == door)
			return qtrue;
	}
	return qfalse;
}

/*
==================
Breaching
==================
*/

static void BotBR_SetState(bot_state_t *bs, int state) {
	bs->br_state = state;
	bs->br_stateTime = FloatTime();
}

/*
Squarely in front of the door's face, not off to the side where a throw
would glance off the frame
*/
static qboolean BotBR_InFrontOfDoor(bot_state_t *bs, int door) {
	gentity_t *ent = &g_entities[door];
	vec3_t size;
	int thin;
	float lo, hi, face;

	VectorSubtract(ent->r.absmax, ent->r.absmin, size);
	thin = size[0] < size[1] ? 0 : 1;
	lo = ent->r.absmin[!thin] + 4;
	hi = ent->r.absmax[!thin] - 4;
	if (lo > hi)
		lo = hi = (lo + hi) * 0.5f;
	if (bs->origin[!thin] < lo || bs->origin[!thin] > hi)
		return qfalse;
	face = bs->origin[thin] > ent->r.absmax[thin] ? bs->origin[thin] - ent->r.absmax[thin] :
		ent->r.absmin[thin] - bs->origin[thin];
	return face > 0 && face < 80;
}

static void BotBR_BlastPoint(bot_state_t *bs, int door, vec3_t out);

/*
Starts a breach when a robber with dynamite is close to an intact vault
door it can see
*/
static void BotBR_CheckBreach(bot_state_t *bs) {
	brVault_t *vault;
	vec3_t stand, center;
	trace_t tr;
	int door;

	if (bs->br_state != BRS_NONE || !BotBR_HasDynamite(&bs->cur_ps) ||
		bs->cur_ps.powerups[PW_GOLD] || bs->br_nextBreach > FloatTime())
		return;
	// win the fight first; a lit stick in a gunfight ends badly
	if (bs->enemy >= 0 && bs->enemy < MAX_CLIENTS &&
		Distance(g_entities[bs->enemy].r.currentOrigin, bs->origin) < 1000)
		return;

	vault = BotBR_TargetVault(bs);
	if (!vault || BotBR_VaultOpen(vault))
		return;
	door = BotBR_DoorToBreach(bs, vault, stand);
	if (door < 0 ||
		BotBR_DistToBox(bs->origin, g_entities[door].r.absmin, g_entities[door].r.absmax) >
			BR_THROW_RANGE ||
		BotBR_DoorBeingBreached(bs, door))
		return;

	if (!BotBR_InFrontOfDoor(bs, door))
		return;
	BotBR_BlastPoint(bs, door, center);
	trap_Trace(&tr, bs->eye, NULL, NULL, center, bs->entitynum, MASK_SOLID);
	if (tr.fraction < 1.0f && tr.entityNum != door)
		return;

	bs->br_door = door;
	BotBR_SetState(bs, BRS_EQUIP);
}

/*
Remembers where the bot walked lately, so it can retrace its steps when it
has to get away from dynamite
*/
static void BotBR_RecordTrail(bot_state_t *bs) {
	vec3_t *last;

	if (bs->areanum && trap_AAS_AreaReachability(bs->areanum))
		bs->br_lastArea = bs->areanum;
	// running back along the trail; adding to it would shift it under us
	if (bs->br_trailTime > FloatTime() || bs->br_fleeUntil > FloatTime())
		return;
	bs->br_trailTime = FloatTime() + 0.25f;
	if (bs->br_trailCount) {
		last = &bs->br_trail[(bs->br_trailHead + BR_TRAIL_LEN - 1) % BR_TRAIL_LEN];
		if (Distance(*last, bs->origin) < 40)
			return;
		// respawned or teleported: the old trail leads nowhere useful
		if (Distance(*last, bs->origin) > 400)
			bs->br_trailCount = 0;
	}
	VectorCopy(bs->origin, bs->br_trail[bs->br_trailHead]);
	bs->br_trailHead = (bs->br_trailHead + 1) % BR_TRAIL_LEN;
	if (bs->br_trailCount < BR_TRAIL_LEN)
		bs->br_trailCount++;
}

// is p behind something solid as seen from an explosion at blast?
static qboolean BotBR_Shielded(vec3_t blast, vec3_t p, int ignore) {
	trace_t tr;
	vec3_t eye;

	VectorCopy(p, eye);
	eye[2] += 16;
	trap_Trace(&tr, blast, NULL, NULL, eye, ignore, MASK_SOLID);
	return tr.fraction < 1.0f && !tr.startsolid;
}

static qboolean BotBR_SafeFrom(vec3_t blast, vec3_t p, int ignore) {
	float d = Distance(blast, p);
	return d >= BR_SAFE_DIST || (d >= 160 && BotBR_Shielded(blast, p, ignore));
}

/*
Choose where to run from dynamite about to go off at blast: back along the
way the bot came, to the first spot out of the blast radius or behind a
wall, else whatever safe spot nearby is quickest to reach
*/
static void BotBR_PickRetreat(bot_state_t *bs, vec3_t blast, int ignore) {
	vec3_t *p, q;
	int i, j, bestTime = 9999999;

	VectorCopy(blast, bs->br_danger);
	bs->br_fleeCrumb = bs->br_fleeStep = 0;
	for (i = 1; i <= bs->br_trailCount; i++) {
		p = &bs->br_trail[(bs->br_trailHead + BR_TRAIL_LEN - i) % BR_TRAIL_LEN];
		if (BotBR_SafeFrom(blast, *p, ignore)) {
			VectorCopy(*p, bs->br_retreat);
			bs->br_fleeCrumb = i;
			bs->br_fleeStep = 1;
			return;
		}
	}

	// away from the blast first, then any direction
	VectorCopy(bs->origin, bs->br_retreat);
	for (j = 0; j < 2; j++) {
		float dist = j ? 260 : 420;
		for (i = 0; i < 16; i++) {
			vec3_t dir;
			int area, t;
			float yaw = i * 22.5f;

			VectorSet(dir, cos(DEG2RAD(yaw)), sin(DEG2RAD(yaw)), 0);
			VectorMA(bs->origin, dist, dir, q);
			area = BotBR_PointArea(q);
			if (!area || !BotBR_SafeFrom(blast, q, ignore))
				continue;
			t = BotBR_TravelTime(bs, q, area);
			// heading towards the blast costs extra
			if (Distance(q, blast) < Distance(bs->origin, blast))
				t += 150;
			if (t < bestTime && t < 450) {
				bestTime = t;
				VectorCopy(q, bs->br_retreat);
			}
		}
		if (bestTime < 9999999)
			return;
	}
}

// where a door blown by dynamite at its foot explodes from
static void BotBR_BlastPoint(bot_state_t *bs, int door, vec3_t out) {
	BotBR_DoorFront(door, bs->origin, 12, 0, out);
	out[2] = g_entities[door].r.absmin[2] + 8;
}

/*
Burning dynamite close enough to hurt: thrown sticks, and for robbers a
teammate lighting one at a door
*/
static qboolean BotBR_FindDanger(bot_state_t *bs, vec3_t where, int *ignore) {
	int i;
	float best = BR_SAFE_DIST;
	qboolean found = qfalse;

	for (i = MAX_CLIENTS; i < level.num_entities; i++) {
		gentity_t *ent = &g_entities[i];
		float d;
		if (!ent->inuse || ent->s.eType != ET_MISSILE || ent->s.weapon != WP_DYNAMITE ||
			!ent->think || ent->nextthink <= level.time)
			continue;
		d = Distance(ent->r.currentOrigin, bs->origin);
		if (d < best && !BotBR_SafeFrom(ent->r.currentOrigin, bs->origin, i)) {
			best = d;
			VectorCopy(ent->r.currentOrigin, where);
			*ignore = i;
			found = qtrue;
		}
	}
	if (!BotBR_IsRobber(bs))
		return found;
	for (i = 0; i < MAX_CLIENTS; i++) {
		bot_state_t *other = botstates[i];
		vec3_t blast;
		float d;
		if (!other || !other->inuse || other == bs || other->br_door <= 0 ||
			(other->br_state != BRS_LIGHT && other->br_state != BRS_THROWN && other->br_state != BRS_RELEASE) ||
			!BotBR_IsRobber(other))
			continue;
		BotBR_BlastPoint(other, other->br_door, blast);
		d = Distance(blast, bs->origin);
		if (d < best && !BotBR_SafeFrom(blast, bs->origin, other->br_door)) {
			best = d;
			VectorCopy(blast, where);
			*ignore = other->br_door;
			found = qtrue;
		}
	}
	return found;
}

static void BotBR_MoveToRetreat(bot_state_t *bs) {
	bot_goal_t g;
	bot_moveresult_t mr;
	vec3_t target;

	if (bs->br_fleeCrumb > 0) {
		// retrace our steps: AAS routes ignore doors and may lead through
		// the very door the dynamite is about to blow
		float *crumb;
		vec3_t dir;
		for (;;) {
			crumb = bs->br_trail[(bs->br_trailHead + BR_TRAIL_LEN - bs->br_fleeStep) % BR_TRAIL_LEN];
			VectorSubtract(crumb, bs->origin, dir);
			dir[2] = 0;
			if (VectorLength(dir) > 28 || bs->br_fleeStep >= bs->br_fleeCrumb)
				break;
			bs->br_fleeStep++;
		}
		if (VectorNormalize(dir) < 28 && bs->br_fleeStep >= bs->br_fleeCrumb)
			return;
		if (!trap_BotMoveInDirection(bs->ms, dir, 400, MOVE_WALK)) {
			// something in the way: let the router try
			if (BotBR_SetGoal(&g, crumb, -1))
				trap_BotMoveToGoal(&mr, bs->ms, &g, TFL_DEFAULT);
		}
		if (bs->enemy < 0)
			vectoangles(dir, bs->ideal_viewangles);
		return;
	}

	if (Distance(bs->origin, bs->br_retreat) < 24 || !BotBR_SetGoal(&g, bs->br_retreat, -1))
		return;
	trap_BotMoveToGoal(&mr, bs->ms, &g, TFL_DEFAULT);
	if (!(mr.flags & (MOVERESULT_MOVEMENTVIEWSET | MOVERESULT_MOVEMENTVIEW)) && bs->enemy < 0 &&
		trap_BotMovementViewTarget(bs->ms, &g, TFL_DEFAULT, 300, target)) {
		VectorSubtract(target, bs->origin, target);
		vectoangles(target, bs->ideal_viewangles);
	}
}

/*
Keeps any bot away from dynamite about to go off. Returns true while
running from it.
*/
static qboolean BotBR_Flee(bot_state_t *bs) {
	vec3_t where;
	int ignore = ENTITYNUM_NONE;

	if (BotBR_FindDanger(bs, where, &ignore)) {
		// rethink when the danger moved, or the old spot isn't safe from it
		if (bs->br_fleeUntil < FloatTime() || Distance(where, bs->br_danger) > 64 ||
			!BotBR_SafeFrom(where, bs->br_retreat, ignore))
			BotBR_PickRetreat(bs, where, ignore);
		bs->br_fleeUntil = FloatTime() + 0.5f;
	}
	if (bs->br_fleeUntil < FloatTime())
		return qfalse;
	if (bot_br_debug.integer > 1)
		G_Printf("BRFLEE %d t=%.2f pos=(%.0f %.0f %.0f) danger=(%.0f %.0f %.0f) retreat=(%.0f %.0f %.0f)\n", bs->client, FloatTime(),
			bs->origin[0], bs->origin[1], bs->origin[2], bs->br_danger[0], bs->br_danger[1], bs->br_danger[2],
			bs->br_retreat[0], bs->br_retreat[1], bs->br_retreat[2]);
	BotBR_MoveToRetreat(bs);
	return qtrue;
}

/*
Dynamite only comes out for a breach. If a breach was abandoned with the
stick in hand, switch back to a gun, throwing it far off first if it's lit.
*/
static qboolean BotBR_OwnDynamiteFlying(bot_state_t *bs) {
	int i;
	for (i = MAX_CLIENTS; i < level.num_entities; i++) {
		gentity_t *ent = &g_entities[i];
		if (ent->inuse && ent->s.eType == ET_MISSILE && ent->s.weapon == WP_DYNAMITE &&
			ent->r.ownerNum == bs->client && ent->think && ent->nextthink > level.time)
			return qtrue;
	}
	return qfalse;
}

static void BotBR_PutAwayDynamite(bot_state_t *bs) {
	if (bs->cur_ps.weapon != WP_DYNAMITE && bs->weaponnum != WP_DYNAMITE)
		return;
	if (bs->cur_ps.weapon == WP_DYNAMITE && bs->cur_ps.stats[STAT_WP_MODE] < 0) {
		vec3_t angles;
		VectorCopy(bs->viewangles, angles);
		if (bs->enemy >= 0) {
			vec3_t dir;
			VectorSubtract(g_entities[bs->enemy].r.currentOrigin, bs->origin, dir);
			if (VectorLength(dir) > BR_SAFE_DIST)
				vectoangles(dir, angles);
		}
		angles[PITCH] = -25;	// lob it
		VectorCopy(angles, bs->ideal_viewangles);
		VectorCopy(angles, bs->viewangles);
		trap_EA_View(bs->client, bs->viewangles);
		if (bs->cur_ps.weaponTime <= 0)
			trap_EA_Attack(bs->client);
		return;
	}
	bs->weaponnum = WP_DYNAMITE == bs->weaponnum ? WP_NONE : bs->weaponnum;
	BotChooseWeapon(bs);
	trap_EA_SelectWeapon(bs->client, bs->weaponnum);
}

/*
Called after the AI nodes ran, so the breach overrides their choice of
weapon, view and buttons
*/
void BotBR_Actions(bot_state_t *bs) {
	vec3_t center, dir, angles;
	float elapsed;

	if (!bot_br_objectives.integer || g_gametype.integer != GT_BR)
		return;
	BotBR_UpdateMapKnowledge();

	if (bs->cur_ps.stats[STAT_HEALTH] <= 0 || bs->cur_ps.pm_type != PM_NORMAL) {
		bs->br_state = BRS_NONE;
		bs->br_trailCount = 0;
		return;
	}
	BotBR_RecordTrail(bs);
	if (!BotBR_IsRobber(bs)) {
		bs->br_state = BRS_NONE;
		BotBR_Flee(bs);
		return;
	}

	// lighting our own stick is the one time to stand next to dynamite
	if (bs->br_state != BRS_EQUIP && bs->br_state != BRS_LIGHT && bs->br_state != BRS_RELEASE &&
		BotBR_Flee(bs))
		return;

	BotBR_CheckBreach(bs);
	if (bs->br_state == BRS_NONE) {
		BotBR_PutAwayDynamite(bs);
		return;
	}

	elapsed = FloatTime() - bs->br_stateTime;
	if (bs->br_door <= 0 || !BotBR_DoorIntact(bs->br_door)) {
		// the door went down (or someone else blew it)
		bs->br_state = BRS_NONE;
		return;
	}

	BotBR_DoorCenter(bs->br_door, center);

	switch (bs->br_state) {
	case BRS_EQUIP:
		if (!BotBR_HasDynamite(&bs->cur_ps) || elapsed > 3.0f ||
			(bs->enemy >= 0 && bs->enemy < MAX_CLIENTS &&
			 Distance(g_entities[bs->enemy].r.currentOrigin, bs->origin) < 1000)) {
			bs->br_state = BRS_NONE;
			bs->br_nextBreach = FloatTime() + 2.0f;
			return;
		}
		trap_EA_SelectWeapon(bs->client, WP_DYNAMITE);
		bs->weaponnum = WP_DYNAMITE;
		if (bs->cur_ps.weapon == WP_DYNAMITE && bs->cur_ps.weaponstate == WEAPON_READY &&
			bs->cur_ps.weaponTime <= 0) {
			bs->flags |= BFL_ATTACK2;	// alt fire lights the fuse
			BotBR_SetState(bs, BRS_LIGHT);
		}
		break;

	case BRS_LIGHT:
	case BRS_RELEASE:
		trap_EA_SelectWeapon(bs->client, WP_DYNAMITE);
		bs->weaponnum = WP_DYNAMITE;
		if (bs->cur_ps.weapon != WP_DYNAMITE && bs->br_state == BRS_LIGHT) {
			bs->br_state = BRS_NONE;
			return;
		}
		// drop it at the foot of the door, just in front of it
		BotBR_DoorFront(bs->br_door, bs->origin, 6, 0, dir);
		dir[2] = g_entities[bs->br_door].r.absmin[2];
		// stand off to the side the bot is on, so it drops straight in front
		{
			gentity_t *d = &g_entities[bs->br_door];
			int thin = (d->r.absmax[0] - d->r.absmin[0]) < (d->r.absmax[1] - d->r.absmin[1]) ? 0 : 1;
			dir[!thin] = Com_Clamp(d->r.absmin[!thin] + 8, d->r.absmax[!thin] - 8, bs->origin[!thin]);
		}
		VectorSubtract(dir, bs->eye, dir);
		vectoangles(dir, angles);
		VectorCopy(angles, bs->ideal_viewangles);
		VectorCopy(angles, bs->viewangles);
		trap_EA_View(bs->client, bs->viewangles);
		if (bs->br_state == BRS_RELEASE) {
			// the throw goes where we look when it leaves the hand
			if (BotBR_OwnDynamiteFlying(bs) || bs->cur_ps.weapon != WP_DYNAMITE ||
				bs->cur_ps.stats[STAT_WP_MODE] >= 0 || elapsed > 1.5f)
				BotBR_SetState(bs, BRS_THROWN);
		} else if (bs->cur_ps.stats[STAT_WP_MODE] < 0 && elapsed > 0.5f && bs->cur_ps.weaponTime <= 0) {
			trap_EA_Attack(bs->client);
			BotBR_SetState(bs, BRS_RELEASE);
			BotBR_BlastPoint(bs, bs->br_door, center);
			BotBR_PickRetreat(bs, center, bs->br_door);
			bs->br_fleeUntil = FloatTime() + 0.5f;
			if (bot_br_debug.integer)
				G_Printf("BRTHROW %d at=(%.0f %.0f %.0f) blast=(%.0f %.0f %.0f) retreat=(%.0f %.0f %.0f) trail=%d\n", bs->client,
					bs->origin[0], bs->origin[1], bs->origin[2], center[0], center[1], center[2],
					bs->br_retreat[0], bs->br_retreat[1], bs->br_retreat[2], bs->br_trailCount);
		} else if (bs->br_state == BRS_LIGHT && elapsed > 3.0f) {
			// it never lit; give up rather than hold a burning stick
			bs->br_state = BRS_NONE;
			bs->br_nextBreach = FloatTime() + 2.0f;
		}
		break;

	case BRS_THROWN:
		// BotBR_Flee runs us clear while the stick burns
		if (elapsed > 5.0f) {
			bs->br_state = BRS_NONE;
			bs->br_nextBreach = FloatTime() + 1.0f;
		}
		break;
	}
}

/*
==================
Goals
==================
*/

/*
One robber at a time walks up to the door; the rest would only crowd the
spot and stand in the blast. Bot robbers with dynamite defer to whichever
of them is nearest.
*/
static qboolean BotBR_IsBreacher(bot_state_t *bs, int door, vec3_t stand) {
	int i;
	float mine = Distance(bs->origin, stand);

	for (i = 0; i < MAX_CLIENTS; i++) {
		bot_state_t *other = botstates[i];
		if (!other || !other->inuse || other == bs || !BotBR_IsRobber(other) ||
			other->cur_ps.stats[STAT_HEALTH] <= 0 || other->cur_ps.pm_type != PM_NORMAL)
			continue;
		if (other->br_state != BRS_NONE && other->br_door == door)
			return qfalse;
		if (BotBR_HasDynamite(&other->cur_ps) && !other->cur_ps.powerups[PW_GOLD] &&
			Distance(other->origin, stand) < mine - 32)
			return qfalse;
	}
	return qtrue;
}

static qboolean BotBR_RobberGoal(bot_state_t *bs, bot_goal_t *goal) {
	int carrier, gold, door, ordinal, count;
	brVault_t *vault;
	brEscape_t *esc;
	vec3_t p, stand;

	// carrying the gold: run for the nearest escape
	if (bs->cur_ps.powerups[PW_GOLD]) {
		esc = BotBR_NearestEscape(bs);
		return esc && BotBR_SetGoal(goal, esc->point, -1);
	}

	// keep away from dynamite about to go off
	if (bs->br_fleeUntil > FloatTime() && bs->br_state != BRS_EQUIP && bs->br_state != BRS_LIGHT &&
		bs->br_state != BRS_RELEASE && BotBR_SetGoal(goal, bs->br_retreat, -1))
		return qtrue;
	// the breach itself happens where the bot stands
	if (bs->br_state == BRS_EQUIP || bs->br_state == BRS_LIGHT || bs->br_state == BRS_RELEASE)
		return BotBR_SetGoal(goal, bs->origin, -1);

	ordinal = BotBR_TeamOrdinal(bs, &count);

	// a teammate has the gold: escort, then go on to the escape point
	carrier = BotBR_GoldCarrier();
	if (carrier >= 0) {
		vec3_t corigin;
		VectorCopy(g_entities[carrier].client->ps.origin, corigin);
		if (Distance(bs->origin, corigin) > 250)
			return BotBR_SetGoal(goal, corigin, carrier);
		esc = BotBR_EscapeNearPoint(corigin);
		return esc && BotBR_SetGoal(goal, esc->point, -1);
	}

	// gold we can take now
	gold = BotBR_ReachableGold(bs, p);
	if (gold >= 0)
		return BotBR_SetGoal(goal, p, gold);

	// otherwise open a vault
	vault = BotBR_TargetVault(bs);
	if (!vault)
		return qfalse;
	door = BotBR_DoorToBreach(bs, vault, stand);
	if (door < 0)
		return qfalse;

	if (BotBR_HasDynamite(&bs->cur_ps) && BotBR_IsBreacher(bs, door, stand))
		return BotBR_SetGoal(goal, stand, -1);

	// someone else breaches: cover them from a little way back
	BotBR_DoorFront(door, bs->origin, 260, (ordinal % 2 ? 1 : -1) * (64 + 48 * (ordinal / 2)), p);
	if (BotBR_SetGoal(goal, p, -1) && BotBR_TravelTime(bs, goal->origin, goal->areanum) < BR_NO_ROUTE)
		return qtrue;
	if (Distance(bs->origin, stand) < 450)
		return BotBR_SetGoal(goal, bs->origin, -1);
	return BotBR_SetGoal(goal, stand, -1);
}

static qboolean BotBR_DefenderGoal(bot_state_t *bs, bot_goal_t *goal) {
	int carrier, ordinal, count, i, numOpen = 0;
	brVault_t *open[BR_MAX_VAULTS];
	brEscape_t *esc;
	vec3_t p;

	if (bs->br_fleeUntil > FloatTime() && BotBR_SetGoal(goal, bs->br_retreat, -1))
		return qtrue;

	// the gold is moving: cut off the escape nearest to it
	carrier = BotBR_GoldCarrier();
	if (carrier >= 0) {
		vec3_t corigin;
		VectorCopy(g_entities[carrier].client->ps.origin, corigin);
		esc = BotBR_EscapeNearPoint(corigin);
		if (esc && Distance(bs->origin, corigin) > Distance(esc->point, corigin))
			return BotBR_SetGoal(goal, esc->point, -1);
		return BotBR_SetGoal(goal, corigin, carrier);
	}

	ordinal = BotBR_TeamOrdinal(bs, &count);

	// gold lying around (dropped, or in a blown vault): guard it
	for (i = 0; i < br.numVaults; i++) {
		if (BotBR_VaultOpen(&br.vaults[i]))
			open[numOpen++] = &br.vaults[i];
	}
	for (i = MAX_CLIENTS; i < level.num_entities; i++) {
		gentity_t *ent = &g_entities[i];
		if (ent->inuse && ent->classname && !Q_stricmp(ent->classname, "item_money") &&
			(ent->flags & FL_DROPPED_ITEM) && ent->r.linked) {
			VectorCopy(ent->r.currentOrigin, p);
			return BotBR_SetGoal(goal, p, i);
		}
	}
	if (numOpen) {
		VectorCopy(open[ordinal % numOpen]->origin, p);
		// don't all stand on it
		p[0] += (ordinal % 3 - 1) * 64;
		p[1] += ((ordinal / 3) % 3 - 1) * 64;
		return BotBR_SetGoal(goal, p, -1) || BotBR_SetGoal(goal, open[ordinal % numOpen]->origin, -1);
	}

	// closed vaults: one guard per vault, the rest watch the escapes
	if (ordinal < br.numVaults || !br.numEscapes) {
		brVault_t *vault = &br.vaults[ordinal % (br.numVaults ? br.numVaults : 1)];
		vec3_t stand;
		int door;

		if (!br.numVaults)
			return qfalse;
		door = BotBR_DoorToBreach(bs, vault, stand);
		if (door >= 0) {
			// far enough back to shoot whoever comes to the door
			BotBR_DoorFront(door, stand, 300, (ordinal % 2 ? 80 : -80), p);
			if (BotBR_SetGoal(goal, p, -1))
				return qtrue;
			return BotBR_SetGoal(goal, stand, -1);
		}
		VectorCopy(vault->origin, p);
		return BotBR_SetGoal(goal, p, -1);
	}

	esc = &br.escapes[(ordinal - br.numVaults) % br.numEscapes];
	return BotBR_SetGoal(goal, esc->point, -1);
}

/*
The long term goal for a bot in Bank Robbery; qfalse leaves it to the
generic code
*/
qboolean BotBR_LongTermGoal(bot_state_t *bs, bot_goal_t *goal) {
	if (!bot_br_objectives.integer || g_gametype.integer != GT_BR)
		return qfalse;
	BotBR_UpdateMapKnowledge();
	if (!br.numVaults)
		return qfalse;
	if (bs->cur_ps.stats[STAT_HEALTH] <= 0 || bs->cur_ps.pm_type != PM_NORMAL)
		return qfalse;

	{
		qboolean ok = BotBR_IsRobber(bs) ? BotBR_RobberGoal(bs, goal) : BotBR_DefenderGoal(bs, goal);
		if (bot_br_debug.integer && bs->br_debugTime < FloatTime()) {
			bs->br_debugTime = FloatTime() + 2.0f;
			G_Printf("BRGOAL %d %s pos=(%.0f %.0f %.0f) ok=%d goal=(%.0f %.0f %.0f) area=%d ent=%d state=%d door=%d dyn=%d gold=%d enemy=%d\n",
				bs->client, BotBR_IsRobber(bs) ? "R" : "D", bs->origin[0], bs->origin[1], bs->origin[2],
				ok, goal->origin[0], goal->origin[1], goal->origin[2], goal->areanum, goal->entitynum,
				bs->br_state, bs->br_door, bs->cur_ps.ammo[WP_DYNAMITE], bs->cur_ps.powerups[PW_GOLD],
				bs->enemy);
			if (ok && bot_br_debug.integer > 1) {
				vec3_t ahead;
				int r = trap_BotMovementViewTarget(bs->ms, goal, TFL_DEFAULT, 150, ahead);
				G_Printf("  route ok=%d ahead=(%.0f %.0f %.0f) area=%d time=%d\n", r, ahead[0], ahead[1], ahead[2],
					bs->areanum, BotBR_TravelTime(bs, goal->origin, goal->areanum));
			}
		}
		return ok;
	}
}

/*
-1 leaves the decision to the generic code
*/
int BotBR_WantsToRetreat(bot_state_t *bs) {
	if (!bot_br_objectives.integer || g_gametype.integer != GT_BR)
		return -1;
	// the gold carrier keeps running and shoots on the way
	if (bs->cur_ps.powerups[PW_GOLD])
		return qtrue;
	return -1;
}

int BotBR_WantsToChase(bot_state_t *bs) {
	if (!bot_br_objectives.integer || g_gametype.integer != GT_BR)
		return -1;
	// robbers have a job to do; defenders hunt
	if (BotBR_IsRobber(bs))
		return qfalse;
	return -1;
}

void BotBR_RegisterCvars(void) {
	trap_Cvar_Register(&bot_br_objectives, "bot_br_objectives", "1", 0);
	trap_Cvar_Register(&bot_br_debug, "bot_br_debug", "0", 0);
}

void BotBR_UpdateCvars(void) {
	trap_Cvar_Update(&bot_br_objectives);
	trap_Cvar_Update(&bot_br_debug);
}
