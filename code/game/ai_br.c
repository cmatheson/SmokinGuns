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
vmCvar_t bot_br_policy;
vmCvar_t bot_br_explore;
vmCvar_t bot_br_record;
vmCvar_t bot_br_hide;

extern bot_state_t *botstates[MAX_CLIENTS];

#define BR_MAX_VAULTS	4
#define BR_MAX_DOORS	8
#define BR_MAX_ESCAPES	32

// how far from the gold a dynamite-only breakable still counts as its door
#define BR_DOOR_RADIUS	450.0f
// a breacher drops the dynamite from at most this far from the door's
// surface; a throw from further bounces back off the door
#define BR_THROW_RANGE	90.0f
// distance of the spot a breacher walks to in front of a door
#define BR_STAND_DIST	36.0f
// eye height gained at the top of a jump, a little short of it
#define BR_JUMP_HEIGHT	44.0f
// the blast reaches about 250 units
#define BR_SAFE_DIST	380.0f

typedef struct {
	int		money;					// the gold's entity at map start
	vec3_t	origin;
	vec3_t	approach;				// where a bot goes to pick the gold up
	int		approachArea;
	int		doors[BR_MAX_DOORS];
	int		numDoors;
	int		fails[BR_MAX_DOORS];		// breaches that left the door standing
	float	ignoreUntil[BR_MAX_DOORS];	// given up on the door until then
	int		standDoors;				// intact doors when stand was worked out, -1 never
	vec3_t	stand;					// where to go for the gold of an open vault
	int		standArea;
	qboolean standOk;				// the gold is a straight step from stand
	qboolean hasFront;				// stand is off the routing's map: walk from stand to front
	vec3_t	front;
} brVault_t;

typedef struct {
	vec3_t	mins, maxs;
	vec3_t	point;					// a reachable spot inside the trigger, or near it
	int		area;
	qboolean outside;				// point isn't in the trigger: walk the rest
	int		pathLen;				// -1 not searched yet; the walk from point into the trigger
	vec3_t	*path;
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

/*
Some maps guard the gold with a breakable that any weapon opens (their
mappers wrote "weapon" "dynamite", which isn't an item); dynamite does it
too. Glass doesn't count: those are windows.
*/
#define BR_ANY_DOOR_RADIUS	200.0f
#define BR_TYPE_GLASS		64
static qboolean BotBR_IsAnyWeaponDoor(gentity_t *ent) {
	return ent->inuse && ent->classname && !ent->s.weapon && ent->takedamage &&
		!(ent->spawnflags & BR_TYPE_GLASS) && !Q_stricmp(ent->classname, "func_breakable");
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

/*
A routable spot for reaching point: the point itself when the bot can
stand there, else the closest routable area overlapping the box around it
*/
static int BotBR_ApproachPoint(const vec3_t point, const vec3_t mins, const vec3_t maxs, vec3_t out) {
	int areas[64], numAreas, i, area, best = 0;
	float bestDist = 1e9f;

	VectorCopy(point, out);
	area = BotBR_PointArea(out);
	if (area && trap_AAS_AreaReachability(area))
		return area;

	numAreas = trap_AAS_BBoxAreas((float *)mins, (float *)maxs, areas, ARRAY_LEN(areas));
	for (i = 0; i < numAreas; i++) {
		aas_areainfo_t info;
		vec3_t p;
		float d;
		int j;

		if (!trap_AAS_AreaReachability(areas[i]))
			continue;
		trap_AAS_AreaInfo(areas[i], &info);
		// the spot in the area nearest the point, standing on its floor;
		// a tall area's bounds can reach down into the floor of the one
		// below, so go up until the spot is in the area
		for (j = 0; j < 3; j++)
			p[j] = Com_Clamp(MAX(info.mins[j], mins[j]), MIN(info.maxs[j], maxs[j]), point[j]);
		p[2] = MAX(info.mins[2], mins[2]) + 24;
		if (trap_AAS_PointAreaNum(p) != areas[i]) {
			vec3_t q;
			VectorCopy(p, q);
			for (q[2] = MAX(info.mins[2], mins[2]) + 1; q[2] < MIN(info.maxs[2], maxs[2]); q[2] += 8)
				if (trap_AAS_PointAreaNum(q) == areas[i])
					break;
			if (q[2] < MIN(info.maxs[2], maxs[2]))
				VectorCopy(q, p);
			else if (trap_PointContents(p, ENTITYNUM_NONE) & CONTENTS_SOLID)
				continue;
		}
		d = Distance(p, point);
		if (d < bestDist) {
			bestDist = d;
			best = areas[i];
			VectorCopy(p, out);
		}
	}
	return best;
}

static void BotBR_ForgetPolicy(void);

static void BotBR_BuildMapKnowledge(void) {
	int i, j;

	memset(&br, 0, sizeof(br));
	br.valid = qtrue;
	BotBR_ForgetPolicy();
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
		{
			vec3_t mins, maxs;
			VectorSet(mins, vault->origin[0] - 128, vault->origin[1] - 128, vault->origin[2] - 96);
			VectorSet(maxs, vault->origin[0] + 128, vault->origin[1] + 128, vault->origin[2] + 64);
			vault->approachArea = BotBR_ApproachPoint(vault->origin, mins, maxs, vault->approach);
			vault->standDoors = -1;
		}

		for (j = MAX_CLIENTS; j < level.num_entities && vault->numDoors < BR_MAX_DOORS; j++) {
			if (!BotBR_IsVaultDoor(&g_entities[j]))
				continue;
			if (BotBR_DistToBox(vault->origin, g_entities[j].r.absmin, g_entities[j].r.absmax) <
				BR_DOOR_RADIUS)
				vault->doors[vault->numDoors++] = j;
		}
		for (j = MAX_CLIENTS; j < level.num_entities && !vault->numDoors; j++) {
			if (BotBR_IsAnyWeaponDoor(&g_entities[j]) &&
				BotBR_DistToBox(vault->origin, g_entities[j].r.absmin, g_entities[j].r.absmax) <
				BR_ANY_DOOR_RADIUS)
				vault->doors[vault->numDoors++] = j;
		}
	}

	for (i = MAX_CLIENTS; i < level.num_entities && br.numEscapes < BR_MAX_ESCAPES; i++) {
		gentity_t *ent = &g_entities[i];
		brEscape_t *esc;

		if (!ent->inuse || !ent->classname || Q_stricmp(ent->classname, "trigger_escape"))
			continue;

		// a long trigger gets a point every so often, so bots go to the
		// nearest part of it
		{
			static const float reach[] = { 15, 96, 224, 384 };
			int k;
			int nx = (int)ceil((ent->r.absmax[0] - ent->r.absmin[0]) / 512.0f);
			int ny = (int)ceil((ent->r.absmax[1] - ent->r.absmin[1]) / 512.0f);
			int x, y;
			nx = MAX(nx, 1);
			ny = MAX(ny, 1);
			for (x = 0; x < nx; x++) {
				for (y = 0; y < ny && br.numEscapes < BR_MAX_ESCAPES; y++) {
					vec3_t center, mins, maxs;
					esc = &br.escapes[br.numEscapes];
					VectorCopy(ent->r.absmin, esc->mins);
					VectorCopy(ent->r.absmax, esc->maxs);
					esc->mins[0] = ent->r.absmin[0] + (ent->r.absmax[0] - ent->r.absmin[0]) * x / nx;
					esc->maxs[0] = ent->r.absmin[0] + (ent->r.absmax[0] - ent->r.absmin[0]) * (x + 1) / nx;
					esc->mins[1] = ent->r.absmin[1] + (ent->r.absmax[1] - ent->r.absmin[1]) * y / ny;
					esc->maxs[1] = ent->r.absmin[1] + (ent->r.absmax[1] - ent->r.absmin[1]) * (y + 1) / ny;
					VectorAdd(esc->mins, esc->maxs, center);
					VectorScale(center, 0.5f, center);
					center[2] = esc->mins[2] + 24;
					// the player only has to touch the trigger; some lie past
					// a jump the AAS doesn't know, so look further out for
					// a spot to make the last bit from
					for (k = 0; k < ARRAY_LEN(reach) && !esc->area; k++) {
						VectorSet(mins, esc->mins[0] - reach[k], esc->mins[1] - reach[k], esc->mins[2] - 56 - reach[k]);
						VectorSet(maxs, esc->maxs[0] + reach[k], esc->maxs[1] + reach[k], esc->maxs[2] + 24);
						esc->area = BotBR_ApproachPoint(center, mins, maxs, esc->point);
						esc->outside = k > 0;
					}
					// finding the area can move the point; a player standing
					// there must touch the trigger
					if (esc->area && (esc->point[0] + 15 < esc->mins[0] || esc->point[0] - 15 > esc->maxs[0] ||
						esc->point[1] + 15 < esc->mins[1] || esc->point[1] - 15 > esc->maxs[1] ||
						esc->point[2] + 32 < esc->mins[2] || esc->point[2] - 24 > esc->maxs[2]))
						esc->outside = qtrue;
					if (esc->area) {
						esc->pathLen = -1;
						br.numEscapes++;
					}
				}
			}
		}
	}

	G_Printf("Bank Robbery bots: %d vaults (doors:", br.numVaults);
	for (i = 0; i < br.numVaults; i++)
		G_Printf(" %d", br.vaults[i].numDoors);
	G_Printf("), %d escapes\n", br.numEscapes);
	if (bot_br_debug.integer) {
		for (i = 0; i < br.numVaults; i++) {
			brVault_t *v = &br.vaults[i];
			G_Printf("BRVAULT %d gold=(%.0f %.0f %.0f) approach=(%.0f %.0f %.0f) area=%d\n", i,
				v->origin[0], v->origin[1], v->origin[2], v->approach[0], v->approach[1], v->approach[2],
				v->approachArea);
			for (j = 0; j < v->numDoors; j++) {
				gentity_t *d = &g_entities[v->doors[j]];
				G_Printf("  door %d (%.0f %.0f %.0f)-(%.0f %.0f %.0f) health=%d\n", v->doors[j],
					d->r.absmin[0], d->r.absmin[1], d->r.absmin[2], d->r.absmax[0], d->r.absmax[1], d->r.absmax[2],
					d->health);
			}
		}
		for (i = 0; i < br.numEscapes; i++)
			G_Printf("BRESCAPE %d point=(%.0f %.0f %.0f) area=%d outside=%d\n", i,
				br.escapes[i].point[0], br.escapes[i].point[1], br.escapes[i].point[2],
				br.escapes[i].area, br.escapes[i].outside);
	}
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

/*
bot_br_hide 1 takes defender bots out of play, to test whether robbers
can pull off a robbery on their own: they stand still, invisible, out of
reach and unhurt, and keep the round going
*/
qboolean BotBR_Hidden(bot_state_t *bs) {
	gentity_t *ent = &g_entities[bs->client];

	if (!bot_br_hide.integer || g_gametype.integer != GT_BR || BotBR_IsRobber(bs) ||
		bs->cur_ps.stats[STAT_HEALTH] <= 0)
		return qfalse;
	ent->r.svFlags |= SVF_NOCLIENT;
	ent->r.contents = 0;
	ent->takedamage = qfalse;
	return qtrue;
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
/*
Open once any of its doors is down, unless a door right up against the gold
(a safe inside the vault room) still stands
*/
#define BR_INNER_DOOR_DIST	32.0f
static qboolean BotBR_VaultOpen(brVault_t *vault) {
	int i;
	qboolean open = !vault->numDoors;

	for (i = 0; i < vault->numDoors; i++) {
		gentity_t *door = &g_entities[vault->doors[i]];
		if (!BotBR_DoorIntact(vault->doors[i]))
			open = qtrue;
		else if (BotBR_DistToBox(vault->origin, door->r.absmin, door->r.absmax) < BR_INNER_DOOR_DIST)
			return qfalse;
	}
	return open;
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
static int BotBR_GoldStand(brVault_t *vault, vec3_t out);

static int BotBR_ReachableGold(bot_state_t *bs, vec3_t origin) {
	int i, area, best = -1, bestTime = 9999999;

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
		if (vault && VectorCompare(ent->r.currentOrigin, vault->origin)) {
			area = BotBR_GoldStand(vault, p);
		} else {
			vec3_t mins, maxs;
			VectorSet(mins, ent->r.currentOrigin[0] - 96, ent->r.currentOrigin[1] - 96, ent->r.currentOrigin[2] - 96);
			VectorSet(maxs, ent->r.currentOrigin[0] + 96, ent->r.currentOrigin[1] + 96, ent->r.currentOrigin[2] + 64);
			area = BotBR_ApproachPoint(ent->r.currentOrigin, mins, maxs, p);
		}
		if (!area)
			continue;
		t = BotBR_TravelTime(bs, p, area);
		if (t < BR_NO_ROUTE && t < bestTime) {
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
// lies flat, like a trapdoor or a lid
static qboolean BotBR_IsHatch(int door) {
	gentity_t *ent = &g_entities[door];
	vec3_t size;

	VectorSubtract(ent->r.absmax, ent->r.absmin, size);
	return size[2] < size[0] && size[2] < size[1];
}

// is point within the door's slab, so neither face is clearly its side?
static qboolean BotBR_DoorInPlane(int door, const vec3_t point) {
	gentity_t *ent = &g_entities[door];
	vec3_t size;
	int thin;

	VectorSubtract(ent->r.absmax, ent->r.absmin, size);
	thin = size[0] < size[1] ? 0 : 1;
	return point[thin] > ent->r.absmin[thin] - 8 && point[thin] < ent->r.absmax[thin] + 8;
}

// a safe or strongbox the gold sits in, rather than a door in a wall
static qboolean BotBR_IsBox(int door, const vec3_t gold) {
	gentity_t *ent = &g_entities[door];
	int i;

	for (i = 0; i < 3; i++) {
		if (gold[i] < ent->r.absmin[i] - 8 || gold[i] > ent->r.absmax[i] + 8)
			return qfalse;
	}
	return !BotBR_IsHatch(door);
}

// a point dist out from one vertical face of a door, level with its bottom
static void BotBR_FacePoint(int door, int axis, int side, float dist, vec3_t out) {
	gentity_t *ent = &g_entities[door];

	BotBR_DoorCenter(door, out);
	out[axis] = (side > 0 ? ent->r.absmax[axis] : ent->r.absmin[axis]) + side * dist;
	out[2] = ent->r.absmin[2] + 24;
}

// nothing solid between a and b for a walking player, steps aside
static qboolean BotBR_ClearWalk(const vec3_t a, const vec3_t b) {
	static const vec3_t mins = { -15, -15, -6 }, maxs = { 15, 15, 32 };
	vec3_t end;
	trace_t tr;

	VectorSet(end, b[0], b[1], a[2]);
	if (fabs(b[2] - a[2]) > 64)
		return qfalse;
	trap_Trace(&tr, a, mins, maxs, end, ENTITYNUM_NONE, MASK_PLAYERSOLID);
	return !tr.startsolid && tr.fraction >= 1.0f;
}

/*
The intact door of a vault that the bot can best get to, the spot to throw
from in front of it that the routing can reach, and optionally the ideal
spot right in front of it, which may lie off the routing's map
*/
static int BotBR_DoorToBreachFront(bot_state_t *bs, brVault_t *vault, vec3_t stand, vec3_t front) {
	static const float dists[] = { BR_STAND_DIST, 64, 100 };
	int i, k, f, best = -1, bestTime = 9999999;

	for (i = 0; i < vault->numDoors; i++) {
		int door = vault->doors[i], t, numFaces = 0, isBox;
		int faces[4][2];
		vec3_t center, size;

		if (!BotBR_DoorIntact(door) || vault->ignoreUntil[i] > FloatTime())
			continue;
		BotBR_DoorCenter(door, center);
		VectorSubtract(g_entities[door].r.absmax, g_entities[door].r.absmin, size);
		isBox = BotBR_IsBox(door, vault->origin);
		if (isBox) {
			// any side of a strongbox will do
			for (f = 0; f < 4; f++) {
				faces[numFaces][0] = f >> 1;
				faces[numFaces++][1] = (f & 1) ? 1 : -1;
			}
		} else {
			// the face away from the gold is the outside; the routing
			// ignores the door and would happily lead through it to the
			// inside. When the gold sits in the door's own plane, try both.
			int thin = size[0] < size[1] ? 0 : 1;
			if (BotBR_DoorInPlane(door, vault->origin)) {
				faces[numFaces][0] = thin;
				faces[numFaces++][1] = 1;
				faces[numFaces][0] = thin;
				faces[numFaces++][1] = -1;
			} else {
				faces[numFaces][0] = thin;
				faces[numFaces++][1] = center[thin] >= vault->origin[thin] ? 1 : -1;
			}
		}
		for (f = 0; f < numFaces; f++) {
			vec3_t p, q0;
			int area;

			// a face set into a wall is no place for a stick
			BotBR_FacePoint(door, faces[f][0], faces[f][1], 8, q0);
			q0[2] = center[2];
			if (trap_PointContents(q0, door) & CONTENTS_SOLID)
				continue;
			// nor one behind a wall from the spot in front of it
			{
				// floors and steps around a door don't count
				static const vec3_t pmins = { -15, -15, 0 }, pmaxs = { 15, 15, 32 };
				vec3_t q8;
				trace_t tr;
				VectorCopy(q0, q8);
				BotBR_FacePoint(door, faces[f][0], faces[f][1], BR_STAND_DIST, q0);
				q0[2] = q8[2];
				trap_Trace(&tr, q0, NULL, NULL, q8, door, MASK_SOLID);
				if (tr.fraction < 1.0f || tr.startsolid)
					continue;
				// a strongbox's clip can cover a shell of wall with the door
				// in one side of it: the way in has to meet the door first
				if (isBox) {
					trap_Trace(&tr, q8, NULL, NULL, center, ENTITYNUM_NONE, MASK_SOLID | CONTENTS_BODY);
					if (tr.fraction < 1.0f && tr.entityNum != door)
						continue;
				}
				BotBR_FacePoint(door, faces[f][0], faces[f][1], BR_STAND_DIST, q0);
				trap_Trace(&tr, q0, pmins, pmaxs, q0, door, MASK_PLAYERSOLID);
				if (tr.startsolid) {
					// no room to stand right there; up close in a narrow
					// space, or a step back if the way to the door is open
					BotBR_FacePoint(door, faces[f][0], faces[f][1], 20, q0);
					trap_Trace(&tr, q0, pmins, pmaxs, q0, door, MASK_PLAYERSOLID);
					if (tr.startsolid) {
						BotBR_FacePoint(door, faces[f][0], faces[f][1], 64, q0);
						trap_Trace(&tr, q0, pmins, pmaxs, q0, door, MASK_PLAYERSOLID);
						if (tr.startsolid)
							continue;
					}
				}
			}
			BotBR_FacePoint(door, faces[f][0], faces[f][1], BR_STAND_DIST, q0);
			// right in front if there's floor there, else a little back
			for (k = 0; k < ARRAY_LEN(dists); k++) {
				vec3_t mins, maxs, q;
				BotBR_FacePoint(door, faces[f][0], faces[f][1], dists[k], q);
				// a door may be set in the side of a raised floor; a box
				// stands on the floor the bot needs
				VectorSet(mins, q[0] - 48, q[1] - 48, q[2] - (isBox ? 64 : 160));
				VectorSet(maxs, q[0] + 48, q[1] + 48, q[2] + 32);
				area = BotBR_ApproachPoint(q, mins, maxs, p);
				t = BotBR_TravelTime(bs, p, area);
				if (bot_br_debug.integer > 3)
					G_Printf("BRDIST %d door %d face %d/%d dist %.0f q=(%.0f %.0f %.0f) p=(%.0f %.0f %.0f) area=%d t=%d\n",
						bs->client, door, faces[f][0], faces[f][1], dists[k], q[0], q[1], q[2], p[0], p[1], p[2], area, t);
				if (t < BR_NO_ROUTE)
					break;
			}
			// no floor the routing knows near the door: from further off,
			// if the bot can walk straight to the front from there
			if (t >= BR_NO_ROUTE) {
				vec3_t mins, maxs;
				VectorSet(mins, q0[0] - 160, q0[1] - 160, q0[2] - 64);
				VectorSet(maxs, q0[0] + 160, q0[1] + 160, q0[2] + 32);
				area = BotBR_ApproachPoint(q0, mins, maxs, p);
				if (area && BotBR_ClearWalk(p, q0))
					t = BotBR_TravelTime(bs, p, area);
			}
			if (bot_br_debug.integer > 2)
				G_Printf("BRFACE %d door %d face %d/%d q0=(%.0f %.0f %.0f) p=(%.0f %.0f %.0f) area=%d t=%d\n",
					bs->client, door, faces[f][0], faces[f][1], q0[0], q0[1], q0[2], p[0], p[1], p[2], area, t);
			if (t < bestTime && t < BR_NO_ROUTE) {
				bestTime = t;
				best = door;
				VectorCopy(p, stand);
				if (front)
					VectorCopy(q0, front);
			}
		}
	}
	return best;
}

static int BotBR_DoorToBreach(bot_state_t *bs, brVault_t *vault, vec3_t stand) {
	return BotBR_DoorToBreachFront(bs, vault, stand, NULL);
}

/*
Can a bot standing at from walk straight up to the gold and touch it?
Steps and floor seams don't count as being in the way.
*/
#define BR_GOLD_STEP	160.0f
static qboolean BotBR_GoldInStep(const vec3_t from, const vec3_t gold, int passent) {
	static const vec3_t mins = { -15, -15, -6 }, maxs = { 15, 15, 32 };
	vec3_t target;
	trace_t tr;

	if (fabs(gold[2] - from[2]) > 64)
		return qfalse;
	VectorSet(target, gold[0], gold[1], from[2]);
	if (Distance(from, target) > BR_GOLD_STEP)
		return qfalse;
	trap_Trace(&tr, from, mins, maxs, target, passent, MASK_PLAYERSOLID);
	// stopping just short is fine: picking it up only takes a touch
	return !tr.startsolid && (tr.fraction >= 1.0f || Distance(tr.endpos, target) <= 24);
}

/*
Where to go for the gold of an open vault. The routing's spot nearest the
gold may be on the other side of a wall from it, when the vault room
itself is off the routing's map; then the front of a blown door, from
where the bot steps in.
*/
static int BotBR_GoldStand(brVault_t *vault, vec3_t out) {
	int i, f, k, intact = 0;

	for (i = 0; i < vault->numDoors; i++) {
		if (BotBR_DoorIntact(vault->doors[i]))
			intact |= 1 << i;
	}
	if (intact == vault->standDoors) {
		VectorCopy(vault->stand, out);
		return vault->standArea;
	}
	vault->standDoors = intact;
	vault->hasFront = qfalse;
	vault->standOk = vault->approachArea && BotBR_GoldInStep(vault->approach, vault->origin, ENTITYNUM_NONE);
	VectorCopy(vault->approach, vault->stand);
	vault->standArea = vault->approachArea;
	if (!vault->approachArea || !BotBR_GoldInStep(vault->approach, vault->origin, ENTITYNUM_NONE)) {
		qboolean found = qfalse;
		for (i = 0; i < vault->numDoors && !found; i++) {
			int door = vault->doors[i], thin;
			vec3_t size;

			if (intact & (1 << i))
				continue;
			VectorSubtract(g_entities[door].r.absmax, g_entities[door].r.absmin, size);
			thin = size[0] < size[1] ? 0 : 1;
			for (f = 0; f < 4 && !found; f++) {
				int axis = BotBR_IsBox(door, vault->origin) ? f >> 1 : thin;
				int side = (f & 1) ? 1 : -1;
				for (k = 0; k < 3; k++) {
					static const float dists[] = { BR_STAND_DIST, 64, 100 };
					vec3_t q, p, mins, maxs;
					int area;

					BotBR_FacePoint(door, axis, side, dists[k], q);
					VectorSet(mins, q[0] - 48, q[1] - 48, q[2] - 64);
					VectorSet(maxs, q[0] + 48, q[1] + 48, q[2] + 32);
					area = BotBR_ApproachPoint(q, mins, maxs, p);
					if (area && BotBR_GoldInStep(p, vault->origin, ENTITYNUM_NONE)) {
						VectorCopy(p, vault->stand);
						vault->standArea = area;
						vault->hasFront = qfalse;
						vault->standOk = qtrue;
						found = qtrue;
						break;
					}
					// the door's front is off the routing's map too: go
					// to the nearest spot it has, and walk from there
					if (!vault->hasFront && !(trap_PointContents(q, ENTITYNUM_NONE) & CONTENTS_SOLID) &&
						BotBR_GoldInStep(q, vault->origin, ENTITYNUM_NONE)) {
						VectorSet(mins, q[0] - 160, q[1] - 160, q[2] - 160);
						VectorSet(maxs, q[0] + 160, q[1] + 160, q[2] + 32);
						area = BotBR_ApproachPoint(q, mins, maxs, p);
						if (area) {
							VectorCopy(p, vault->stand);
							VectorCopy(q, vault->front);
							vault->standArea = area;
							vault->hasFront = qtrue;
						}
					}
				}
			}
		}
		if (bot_br_debug.integer)
			G_Printf("BRSTAND vault %d stand=(%.0f %.0f %.0f) area=%d found=%d front=%d (%.0f %.0f %.0f)\n",
				(int)(vault - br.vaults), vault->stand[0], vault->stand[1], vault->stand[2], vault->standArea,
				found, vault->hasFront, vault->front[0], vault->front[1], vault->front[2]);
	}
	VectorCopy(vault->stand, out);
	return vault->standArea;
}

static brVault_t *BotBR_TargetVault(bot_state_t *bs) {
	int i, bestTime = 9999999;
	brVault_t *best = NULL;

	for (i = 0; i < br.numVaults; i++) {
		brVault_t *v = &br.vaults[i];
		vec3_t p;
		int t;

		if (BotBR_VaultOpen(v)) {
			int area = BotBR_GoldStand(v, p);
			if (!area)
				continue;
			t = BotBR_TravelTime(bs, p, area);
		}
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
Squarely facing one side of the door, not off past a corner where a throw
would glance off the frame: the bot overlaps the door's extent along every
axis but one, and is close to it along that one. This works for doors in
walls as well as hatches and lids.
*/
static qboolean BotBR_InFrontOfDoor(bot_state_t *bs, int door) {
	gentity_t *ent = &g_entities[door];
	static const vec3_t pmins = { -15, -15, -24 }, pmaxs = { 15, 15, 32 };
	int i, outside = 0;

	for (i = 0; i < 3; i++) {
		float lo = bs->origin[i] + pmins[i], hi = bs->origin[i] + pmaxs[i];
		float gap = 0;
		// a door in a wall may start above the ground the bot stands on,
		// in the side of a raised floor
		if (i == 2 && !BotBR_IsHatch(door) && hi < ent->r.absmin[2] + 4 &&
			ent->r.absmin[2] - hi < 96)
			continue;
		if (hi < ent->r.absmin[i] + 4)
			gap = ent->r.absmin[i] - hi;
		else if (lo > ent->r.absmax[i] - 4)
			gap = lo - ent->r.absmax[i];
		else
			continue;
		if (gap > 80)
			return qfalse;
		outside++;
	}
	return outside <= 1;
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
	if (door < 0)
		return;
	if (bot_br_debug.integer > 2 && Distance(bs->origin, stand) < 120) {
		BotBR_BlastPoint(bs, door, center);
		trap_Trace(&tr, bs->eye, NULL, NULL, center, bs->entitynum, MASK_SOLID);
		G_Printf("BRCHECK %d door=%d pos=(%.0f %.0f %.0f) stand=(%.0f %.0f %.0f) boxdist=%.0f breached=%d front=%d blast=(%.0f %.0f %.0f) trace=%.2f ent=%d\n",
			bs->client, door, bs->origin[0], bs->origin[1], bs->origin[2], stand[0], stand[1], stand[2],
			BotBR_DistToBox(bs->origin, g_entities[door].r.absmin, g_entities[door].r.absmax),
			BotBR_DoorBeingBreached(bs, door), BotBR_InFrontOfDoor(bs, door), center[0], center[1], center[2],
			tr.fraction, tr.entityNum);
	}
	if (BotBR_DistToBox(bs->origin, g_entities[door].r.absmin, g_entities[door].r.absmax) >
			BR_THROW_RANGE ||
		BotBR_DoorBeingBreached(bs, door))
		return;

	if (!BotBR_InFrontOfDoor(bs, door))
		return;
	BotBR_BlastPoint(bs, door, center);
	if (trap_PointContents(center, door) & CONTENTS_SOLID)
		return;
	bs->br_jumpThrow = 0;
	trap_Trace(&tr, bs->eye, NULL, NULL, center, bs->entitynum, MASK_SOLID);
	// a counter or sill just short of the spot stops the stick close enough;
	// the underside of one doesn't
	if (tr.fraction < 1.0f && tr.entityNum != door &&
		(Distance(tr.endpos, center) > 24 || tr.plane.normal[2] < -0.5f)) {
		// over a counter: throw from the top of a jump
		vec3_t high;
		VectorCopy(bs->eye, high);
		high[2] += BR_JUMP_HEIGHT;
		trap_Trace(&tr, high, NULL, NULL, center, bs->entitynum, MASK_SOLID);
		if (tr.fraction < 1.0f && tr.entityNum != door &&
			(Distance(tr.endpos, center) > 24 || tr.plane.normal[2] < -0.5f))
			return;
		bs->br_jumpThrow = 1;
	}

	bs->br_door = door;
	BotBR_SetState(bs, BRS_EQUIP);
}

/*
A door the dynamite didn't open, maybe because there's no floor in front
of it to drop a stick on; after a couple of tries leave it be for a while
*/
static void BotBR_DoorSurvived(int door) {
	int v, d;

	for (v = 0; v < br.numVaults; v++) {
		brVault_t *vault = &br.vaults[v];
		for (d = 0; d < vault->numDoors; d++) {
			if (vault->doors[d] != door)
				continue;
			if (++vault->fails[d] >= 2) {
				vault->fails[d] = 0;
				vault->ignoreUntil[d] = FloatTime() + 60;
			}
		}
	}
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

/*
Where the bot drops its dynamite: just off the face of the door the bot
is facing, on the floor in front of a door in a wall, or on top of a hatch
*/
static void BotBR_BlastPoint(bot_state_t *bs, int door, vec3_t out) {
	gentity_t *ent = &g_entities[door];
	static const vec3_t pmins = { -15, -15, -24 }, pmaxs = { 15, 15, 32 };
	vec3_t end;
	trace_t tr;
	int i, axis = 0, side = 1;
	float bestGap = -1e9f;

	for (i = 0; i < 3; i++) {
		float below = ent->r.absmin[i] - (bs->origin[i] + pmaxs[i]);
		if (i == 2 && !BotBR_IsHatch(door)) {
			// a door set high, like a safe on a counter, still faces sideways
			out[i] = Com_Clamp(MIN(ent->r.absmin[i] + 4, (ent->r.absmin[i] + ent->r.absmax[i]) * 0.5f),
				MAX(ent->r.absmax[i] - 4, (ent->r.absmin[i] + ent->r.absmax[i]) * 0.5f), bs->origin[i]);
			continue;
		}
		float above = (bs->origin[i] + pmins[i]) - ent->r.absmax[i];
		float lo = MIN(ent->r.absmin[i] + 4, (ent->r.absmin[i] + ent->r.absmax[i]) * 0.5f);
		float hi = MAX(ent->r.absmax[i] - 4, (ent->r.absmin[i] + ent->r.absmax[i]) * 0.5f);
		out[i] = Com_Clamp(lo, hi, bs->origin[i]);
		if (below > bestGap) {
			bestGap = below;
			axis = i;
			side = -1;
		}
		if (above > bestGap) {
			bestGap = above;
			axis = i;
			side = 1;
		}
	}
	out[axis] = (side > 0 ? ent->r.absmax[axis] : ent->r.absmin[axis]) + side * 8;
	if (axis == 2)
		return;
	// in front of a door in a wall it comes to rest on the floor
	// (or on whatever the door stands on, when that's above the bot)
	out[2] = MAX(MIN(out[2], bs->origin[2]), ent->r.absmin[2] + 8);
	VectorCopy(out, end);
	end[2] = out[2] - 128;
	trap_Trace(&tr, out, NULL, NULL, end, door, MASK_SOLID);
	if (!tr.startsolid && tr.fraction < 1.0f) {
		VectorCopy(tr.endpos, out);
		out[2] += 8;
	}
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
Some escape triggers lie off the routing's map, past a gap, up some rocks,
or behind the botclip mappers fenced the old bots off with. Search a small
grid around the closest spot the routing knows for a walk into the trigger,
the way the player would move: stepping up, dropping down, never through
anything solid.
*/
#define BR_GRID			16
#define BR_STEPSIZE		22					// as bg_pmove
#define BR_WALK_NORMAL	0.7f
#define BR_JUMP_STEP	40					// up onto a ledge with a jump
#define BR_GRID_HALF	40					// cells each way from the start
#define BR_GRID_SIZE	(BR_GRID_HALF * 2 + 1)
#define BR_MAX_PATH		256

static vec3_t	br_paths[BR_MAX_ESCAPES][BR_MAX_PATH];

// the entity the grid search walks for, which mustn't block itself
static int br_gridPass = ENTITYNUM_NONE;

// from origin, one grid step along (dx, dy); out is where the player ends up
/*
A ladder in the way: up it until the next cell is clear at the top. The
ladder flag only shows on traces that look the surface up in the map's
shader info
*/
#define BR_LADDER_MAX	320

static qboolean BotBR_LadderStep(const vec3_t origin, int dx, int dy, vec3_t ahead) {
	static const vec3_t mins = { -15, -15, -24 }, maxs = { 15, 15, 32 };
	const int mask = MASK_PLAYERSOLID & ~CONTENTS_BOTCLIP;
	vec3_t start, end, top;
	trace_t tr;
	float h;

	VectorCopy(origin, start);
	VectorSet(end, start[0] + dx * BR_GRID, start[1] + dy * BR_GRID, start[2]);
	trap_Trace_New(&tr, start, mins, maxs, end, br_gridPass, mask);
	if (tr.fraction >= 1.0f || tr.startsolid || !(tr.surfaceFlags & SURF_LADDER))
		return qfalse;
	// as high as there's head room
	VectorCopy(origin, top);
	top[2] += BR_LADDER_MAX;
	trap_Trace(&tr, origin, mins, maxs, top, br_gridPass, mask);
	if (tr.startsolid)
		return qfalse;
	for (h = BR_JUMP_STEP + 8; h <= tr.endpos[2] - origin[2]; h += 8) {
		trace_t t2;
		VectorCopy(origin, start);
		start[2] += h;
		VectorSet(ahead, start[0] + dx * BR_GRID, start[1] + dy * BR_GRID, start[2]);
		trap_Trace(&t2, start, mins, maxs, ahead, br_gridPass, mask);
		if (t2.fraction >= 1.0f && !t2.startsolid)
			return qtrue;
	}
	return qfalse;
}

static qboolean BotBR_GridStep(const vec3_t origin, int dx, int dy, vec3_t out) {
	static const vec3_t mins = { -15, -15, -24 }, maxs = { 15, 15, 32 };
	static const float raise[] = { BR_STEPSIZE, BR_JUMP_STEP };
	const int mask = MASK_PLAYERSOLID & ~CONTENTS_BOTCLIP;
	vec3_t up, ahead, down;
	trace_t tr;
	int r;

	// up a step (or a jump if a step won't do; a jump's height would hit
	// a low lintel), across, then down onto the floor
	for (r = 0; r < ARRAY_LEN(raise); r++) {
		VectorCopy(origin, up);
		up[2] += raise[r];
		trap_Trace(&tr, origin, mins, maxs, up, br_gridPass, mask);
		if (tr.allsolid)
			return qfalse;
		VectorCopy(tr.endpos, up);
		VectorSet(ahead, up[0] + dx * BR_GRID, up[1] + dy * BR_GRID, up[2]);
		trap_Trace(&tr, up, mins, maxs, ahead, br_gridPass, mask);
		if (tr.fraction >= 1.0f)
			break;
	}
	if (r == ARRAY_LEN(raise) && !BotBR_LadderStep(origin, dx, dy, ahead)) {
		if (bot_br_debug.integer > 3)
			G_Printf("BRSTEP (%.0f %.0f %.0f) %d %d blocked\n", origin[0], origin[1], origin[2], dx, dy);
		return qfalse;
	}
	VectorCopy(ahead, down);
	down[2] -= BR_JUMP_STEP + 96;
	trap_Trace(&tr, ahead, mins, maxs, down, br_gridPass, mask);
	if (tr.startsolid || tr.fraction >= 1.0f || tr.plane.normal[2] < BR_WALK_NORMAL) {
		if (bot_br_debug.integer > 3)
			G_Printf("BRSTEP (%.0f %.0f %.0f) %d %d floor startsolid=%d frac=%.2f normal=%.2f end=(%.0f %.0f %.0f)\n", origin[0], origin[1], origin[2], dx, dy,
				tr.startsolid, tr.fraction, tr.plane.normal[2], tr.endpos[0], tr.endpos[1], tr.endpos[2]);
		return qfalse;
	}
	if (trap_PointContents(tr.endpos, ENTITYNUM_NONE) & (CONTENTS_LAVA | CONTENTS_SLIME | CONTENTS_NODROP))
		return qfalse;
	VectorCopy(tr.endpos, out);
	return qtrue;
}

/*
Search the grid around start for a walk until the player's box touches
gmins/gmaxs; returns the number of steps put in path, 0 if there's none
*/
// does the routing know a way to the escape from p?
static qboolean BotBR_PointRoutes(const vec3_t p, brEscape_t *esc) {
	int area = BotPointAreaNum((float *)p), t;
	if (!area || !trap_AAS_AreaReachability(area))
		return qfalse;
	if (area == esc->area)
		return qtrue;
	t = trap_AAS_AreaTravelTimeToGoalArea(area, (float *)p, esc->area, TFL_DEFAULT);
	return t > 0 && t < BR_NO_ROUTE;
}

// pass as routeTo: any spot on the routing's map with a way on will do
static brEscape_t br_anyArea;

static qboolean BotBR_PointLinked(const vec3_t p) {
	int area = BotPointAreaNum((float *)p);
	return area && trap_AAS_AreaReachability(area) &&
		(level.noBotclip || !(trap_PointContents((float *)p, ENTITYNUM_NONE) & CONTENTS_BOTCLIP));
}

static int BotBR_GridSearch(const vec3_t origin, int passent, const vec3_t gmins, const vec3_t gmaxs,
	brEscape_t *routeTo, vec3_t *path, int maxLen) {
	static float z[BR_GRID_SIZE * BR_GRID_SIZE];
	static short parent[BR_GRID_SIZE * BR_GRID_SIZE];
	static short queue[BR_GRID_SIZE * BR_GRID_SIZE];
	int head = 0, tail = 0, goal = -1, i, n;
	vec3_t start, rev[BR_MAX_PATH];
	trace_t tr;

	// settle the start onto the floor
	VectorCopy(origin, start);
	{
		static const vec3_t mins = { -15, -15, -24 }, maxs = { 15, 15, 32 };
		vec3_t down;
		static const float nudge[][2] = { { 0, 0 }, { 0, -8 }, { 0, 8 }, { -8, 0 }, { 8, 0 }, { 0, -16 }, { 0, 16 },
			{ -16, 0 }, { 16, 0 } };
		int j;
		// pressed into a wall or a ladder, the box overlaps it a little
		for (j = 0; j < ARRAY_LEN(nudge); j++) {
			VectorSet(down, origin[0] + nudge[j][0], origin[1] + nudge[j][1], origin[2]);
			trap_Trace(&tr, down, mins, maxs, down, passent, MASK_PLAYERSOLID & ~CONTENTS_BOTCLIP);
			if (!tr.startsolid) {
				VectorCopy(down, start);
				break;
			}
		}
		VectorCopy(start, down);
		down[2] -= 64;
		trap_Trace(&tr, start, mins, maxs, down, passent, MASK_PLAYERSOLID & ~CONTENTS_BOTCLIP);
		if (tr.startsolid) {
			if (bot_br_debug.integer > 1)
				G_Printf("BRGRID start (%.0f %.0f %.0f) in solid: ent %d contents %x\n", start[0], start[1], start[2],
					tr.entityNum, tr.contents);
			return 0;
		}
		VectorCopy(tr.endpos, start);
	}
	br_gridPass = passent;
	for (i = 0; i < ARRAY_LEN(parent); i++)
		parent[i] = -2;
	n = BR_GRID_HALF * BR_GRID_SIZE + BR_GRID_HALF;
	parent[n] = -1;
	z[n] = start[2];
	queue[tail++] = n;
	while (head < tail && goal < 0) {
		int cur = queue[head++], cx = cur % BR_GRID_SIZE, cy = cur / BR_GRID_SIZE, dx, dy;
		vec3_t o;
		VectorSet(o, start[0] + (cx - BR_GRID_HALF) * BR_GRID, start[1] + (cy - BR_GRID_HALF) * BR_GRID, z[cur]);
		for (dy = -1; dy <= 1 && goal < 0; dy++) {
			for (dx = -1; dx <= 1; dx++) {
				int nx = cx + dx, ny = cy + dy, next;
				vec3_t p;
				if ((!dx && !dy) || nx < 0 || ny < 0 || nx >= BR_GRID_SIZE || ny >= BR_GRID_SIZE)
					continue;
				next = ny * BR_GRID_SIZE + nx;
				if (parent[next] != -2 || !BotBR_GridStep(o, dx, dy, p))
					continue;
				parent[next] = cur;
				z[next] = p[2];
				queue[tail++] = next;
				// touching it is enough; or anywhere the routing takes over
				if (routeTo == &br_anyArea ? BotBR_PointLinked(p) : routeTo ? BotBR_PointRoutes(p, routeTo) :
					(p[0] + 15 >= gmins[0] && p[0] - 15 <= gmaxs[0] && p[1] + 15 >= gmins[1] &&
					p[1] - 15 <= gmaxs[1] && p[2] + 32 >= gmins[2] && p[2] - 24 <= gmaxs[2])) {
					goal = next;
					break;
				}
			}
		}
	}
	if (goal < 0) {
		if (bot_br_debug.integer > 1) {
			// the explored cell nearest the goal, to see where it stops
			float best = 1e9f;
			vec3_t bp = { 0, 0, 0 }, gc;
			if (routeTo == &br_anyArea)
				VectorCopy(origin, gc);
			else if (routeTo)
				VectorCopy(routeTo->point, gc);
			else {
				VectorAdd(gmins, gmaxs, gc);
				VectorScale(gc, 0.5f, gc);
			}
			for (i = 0; i < tail; i++) {
				vec3_t p;
				VectorSet(p, start[0] + (queue[i] % BR_GRID_SIZE - BR_GRID_HALF) * BR_GRID,
					start[1] + (queue[i] / BR_GRID_SIZE - BR_GRID_HALF) * BR_GRID, z[queue[i]]);
				if (Distance(p, gc) < best) {
					best = Distance(p, gc);
					VectorCopy(p, bp);
				}
			}
			G_Printf("BRGRID no walk: %d cells, nearest (%.0f %.0f %.0f) %.0f from (%.0f %.0f %.0f)\n", tail,
				bp[0], bp[1], bp[2], best, gc[0], gc[1], gc[2]);
		}
		return 0;
	}
	for (n = 0, i = goal; i >= 0 && n < BR_MAX_PATH; i = parent[i], n++)
		VectorSet(rev[n], start[0] + (i % BR_GRID_SIZE - BR_GRID_HALF) * BR_GRID,
			start[1] + (i / BR_GRID_SIZE - BR_GRID_HALF) * BR_GRID, z[i]);
	// a walk too long to store is cut short; following it gets a bot
	// closer, and a search from there finds the rest
	for (i = 0; i < n && i < maxLen; i++)
		VectorCopy(rev[n - 1 - i], path[i]);
	return i;
}

static void BotBR_EscapePath(brEscape_t *esc) {
	int n;

	esc->path = br_paths[esc - br.escapes];
	esc->pathLen = n = BotBR_GridSearch(esc->point, ENTITYNUM_NONE, esc->mins, esc->maxs, NULL, esc->path, BR_MAX_PATH);
	if (!n) {
		// the routing's nearest spot may be a dead end: search out from
		// the trigger for any spot it knows, and walk in from there
		vec3_t start, back[BR_MAX_PATH];
		int i, k = 0, tries = 0, axis;
		float t;
		// along the trigger's edge nearest the spot, a few places to start
		axis = fabs(esc->point[0] - Com_Clamp(esc->mins[0], esc->maxs[0], esc->point[0])) >
			fabs(esc->point[1] - Com_Clamp(esc->mins[1], esc->maxs[1], esc->point[1])) ? 1 : 0;
		for (t = 0.1f; t < 3.0f && !n && tries < 6; t += 0.2f) {
			static const float heights[] = { 48, 128, 256 };
			trace_t tr;
			vec3_t down;
			static const vec3_t mins = { -15, -15, -24 }, maxs = { 15, 15, 32 };
			float f = t - (int)t;
			for (i = 0; i < 3; i++)
				start[i] = Com_Clamp(esc->mins[i] + 16, esc->maxs[i] - 16, esc->point[i]);
			start[axis] = esc->mins[axis] + f * (esc->maxs[axis] - esc->mins[axis]);
			start[2] = MIN(esc->maxs[2] - 32, esc->point[2] + heights[(int)t]);
			VectorCopy(start, down);
			down[2] = esc->mins[2];
			trap_Trace(&tr, start, mins, maxs, down, ENTITYNUM_NONE, MASK_PLAYERSOLID & ~CONTENTS_BOTCLIP);
			if (tr.startsolid || tr.allsolid || tr.fraction >= 1.0f)
				continue;
			VectorCopy(tr.endpos, start);
			tries++;
			k = BotBR_GridSearch(start, ENTITYNUM_NONE, vec3_origin, vec3_origin, &br_anyArea, back, BR_MAX_PATH);
			if (k) {
				int area = BotPointAreaNum(back[k - 1]);
				// make sure it walks the other way too: drops don't climb
				n = BotBR_GridSearch(back[k - 1], ENTITYNUM_NONE, esc->mins, esc->maxs, NULL, esc->path, BR_MAX_PATH);
				if (n && area) {
					VectorCopy(back[k - 1], esc->point);
					esc->area = area;
					esc->pathLen = n;
				} else
					n = 0;
			}
		}
		if (bot_br_debug.integer)
			G_Printf("BRPATH escape %d: walked out from the trigger %d steps, back in %d\n", (int)(esc - br.escapes), k, n);
	}
	if (bot_br_debug.integer) {
		if (!n)
			G_Printf("BRPATH escape %d: no walk in\n", (int)(esc - br.escapes));
		else
			G_Printf("BRPATH escape %d: %d steps from (%.0f %.0f %.0f) to (%.0f %.0f %.0f)\n", (int)(esc - br.escapes),
				n, esc->path[0][0], esc->path[0][1], esc->path[0][2], esc->path[n - 1][0], esc->path[n - 1][1],
				esc->path[n - 1][2]);
	}
}

static qboolean BotBR_LadderAhead(bot_state_t *bs, const vec3_t dir) {
	static const vec3_t mins = { -15, -15, -24 }, maxs = { 15, 15, 32 };
	vec3_t end;
	trace_t tr;

	VectorMA(bs->origin, 24, dir, end);
	trap_Trace_New(&tr, bs->origin, mins, maxs, end, bs->entitynum, MASK_PLAYERSOLID & ~CONTENTS_BOTCLIP);
	return tr.fraction < 1.0f && (tr.surfaceFlags & SURF_LADDER);
}

/*
Head along a searched walk from wherever the bot is on it; false when it
isn't near any step of it
*/
static qboolean BotBR_FollowPath(bot_state_t *bs, vec3_t *path, int len) {
	static const vec3_t mins = { -15, -15, -24 }, maxs = { 15, 15, 32 };
	vec3_t target, dir;
	int i, near = -1;
	float nearDist = 64;

	for (i = 0; i < len; i++) {
		float d = Distance(bs->origin, path[i]);
		if (d < nearDist) {
			nearDist = d;
			near = i;
		}
	}
	if (near < 0)
		return qfalse;
	// the furthest step along within sight, a few ahead at most
	VectorCopy(path[MIN(near + 1, len - 1)], target);
	for (i = MIN(near + 6, len - 1); i > near + 1; i--) {
		trace_t tr;
		if (fabs(path[i][2] - bs->origin[2]) > BR_STEPSIZE)
			continue;
		trap_Trace(&tr, bs->origin, mins, maxs, path[i], bs->entitynum, MASK_PLAYERSOLID & ~CONTENTS_BOTCLIP);
		if (tr.fraction >= 1.0f) {
			VectorCopy(path[i], target);
			break;
		}
	}
	VectorSubtract(target, bs->origin, dir);
	dir[2] = 0;
	if (VectorNormalize(dir) < 1) {
		VectorSubtract(path[len - 1], bs->origin, dir);
		dir[2] = 0;
		VectorNormalize(dir);
	}
	if (bot_br_debug.integer > 1)
		G_Printf("BRFOLLOW %d pos=(%.0f %.0f %.0f) step=%d/%d target=(%.0f %.0f %.0f) vel=%.0f\n", bs->client,
			bs->origin[0], bs->origin[1], bs->origin[2], near, len, target[0], target[1], target[2],
			VectorLength(bs->cur_ps.velocity));
	// mappers fenced the old bots off from vaults and escapes with botclip
	g_entities[bs->client].client->botIgnoreClipUntil = level.time + 500;
	if (target[2] - bs->origin[2] > BR_JUMP_STEP && BotBR_LadderAhead(bs, dir)) {
		// face the ladder and push on: walking into one climbs it
		vectoangles(dir, bs->ideal_viewangles);
		bs->ideal_viewangles[PITCH] = 0;
		VectorCopy(bs->ideal_viewangles, bs->viewangles);
		trap_EA_View(bs->client, bs->viewangles);
		trap_EA_MoveForward(bs->client);
		return qtrue;
	}
	trap_EA_Move(bs->client, dir, 400);
	if (VectorLengthSquared(bs->cur_ps.velocity) < 50 * 50 && bs->cur_ps.groundEntityNum != ENTITYNUM_NONE)
		trap_EA_Jump(bs->client);
	vectoangles(dir, bs->ideal_viewangles);
	return qtrue;
}

/*
From the closest spot the routing knows, follow the searched walk into an
escape trigger
*/
static void BotBR_FinishEscape(bot_state_t *bs) {
	brEscape_t *esc = BotBR_NearestEscape(bs);

	if (!esc || !esc->outside)
		return;
	if (esc->pathLen < 0)
		BotBR_EscapePath(esc);
	if (esc->pathLen)
		BotBR_FollowPath(bs, esc->path, esc->pathLen);
}

/*
A bot heading for an objective that hasn't got anywhere for a while is
caught on something the routing doesn't know about: jump and sidestep
*/
static void BotBR_Unstick(bot_state_t *bs) {
	vec3_t dir, side, up = { 0, 0, 1 };
	float stuck;

	if (Distance(bs->origin, bs->br_stuckPos) > 48 || bs->enemy >= 0 ||
		bs->br_state != BRS_NONE || bs->ainode != AINode_Seek_LTG) {
		VectorCopy(bs->origin, bs->br_stuckPos);
		bs->br_stuckTime = FloatTime();
		return;
	}
	stuck = FloatTime() - bs->br_stuckTime;
	if (stuck < 2.5f)
		return;
	// waiting where it was sent isn't being stuck
	if (Distance(bs->origin, bs->br_goal) < 96)
		return;
	AngleVectors(bs->viewangles, dir, NULL, NULL);
	dir[2] = 0;
	VectorNormalize(dir);
	if (bot_br_debug.integer > 1) {
		trace_t tr;
		vec3_t end, mins = { -15, -15, -24 }, maxs = { 15, 15, 32 };
		VectorMA(bs->origin, 64, dir, end);
		trap_Trace(&tr, bs->origin, mins, maxs, end, bs->entitynum, MASK_PLAYERSOLID);
		if (tr.startsolid) {
			int list[16], n, k;
			vec3_t a, b;
			VectorAdd(bs->origin, mins, a);
			VectorAdd(bs->origin, maxs, b);
			n = trap_EntitiesInBox(a, b, list, 16);
			for (k = 0; k < n; k++)
				if (list[k] != bs->client)
					G_Printf("BRSTUCKIN %d ent=%d %s contents=%x mover=%d angles=(%.0f %.0f %.0f) view=(%.0f %.0f)\n", bs->client, list[k],
						g_entities[list[k]].classname, g_entities[list[k]].r.contents, g_entities[list[k]].moverState,
						g_entities[list[k]].r.currentAngles[0], g_entities[list[k]].r.currentAngles[1],
						g_entities[list[k]].r.currentAngles[2], bs->viewangles[0], bs->viewangles[1]);
			G_Printf("BRSTUCKIN %d pointcontents=%x\n", bs->client, trap_PointContents(bs->origin, bs->entitynum));
		}
		G_Printf("BRSTUCK %d pos=(%.0f %.0f %.0f) dir=(%.2f %.2f) frac=%.2f ent=%d %s contents=%x normal=(%.2f %.2f %.2f) startsolid=%d\n",
			bs->client, bs->origin[0], bs->origin[1], bs->origin[2], dir[0], dir[1], tr.fraction, tr.entityNum,
			tr.entityNum < ENTITYNUM_WORLD ? g_entities[tr.entityNum].classname : "world", tr.contents,
			tr.plane.normal[0], tr.plane.normal[1], tr.plane.normal[2], tr.startsolid);
	}
	CrossProduct(dir, up, side);
	if (((int)(stuck / 1.5f) + bs->client) & 1)
		VectorNegate(side, side);
	VectorAdd(dir, side, dir);
	VectorNormalize(dir);
	trap_BotMoveInDirection(bs->ms, dir, 400, MOVE_JUMP);
	if (stuck > 8.0f) {
		// try somewhere else for a bit
		bs->ltg_time = 0;
		bs->br_stuckTime = FloatTime();
	}
}

/*
Aims at the nearest bit of a breakable in the way and has a go at it with
a weapon that can break it: a gun where there is one, as a knife swing goes
over a low pane. qfalse when it can't be broken that way
*/
#define BR_SHOOT_CLEAR	40

static float BotBR_DistToBox2D(const vec3_t p, const vec3_t mins, const vec3_t maxs) {
	float d[2];
	int i;

	for (i = 0; i < 2; i++)
		d[i] = p[i] < mins[i] ? mins[i] - p[i] : (p[i] > maxs[i] ? p[i] - maxs[i] : 0);
	return sqrt(d[0] * d[0] + d[1] * d[1]);
}

qboolean BotBR_HitBreakable(bot_state_t *bs, int entnum) {
	gentity_t *ent;
	vec3_t aim, dir;
	int i, weapon;

	if (entnum < 0 || entnum >= ENTITYNUM_WORLD)
		return qfalse;
	ent = &g_entities[entnum];
	if (ent->s.eType != ET_BREAKABLE || !ent->takedamage || ent->health <= 0)
		return qfalse;
	if (ent->s.weapon) {
		if (ent->s.weapon == WP_DYNAMITE || !(bs->cur_ps.stats[STAT_WEAPONS] & (1 << ent->s.weapon)))
			return qfalse;
		weapon = ent->s.weapon;
	} else {
		for (weapon = WP_REM58; weapon < WP_DYNAMITE; weapon++)
			if (weapon != WP_GATLING && (bs->cur_ps.stats[STAT_WEAPONS] & (1 << weapon)) && bs->cur_ps.ammo[weapon] > 0)
				break;
		if (weapon >= WP_DYNAMITE)
			weapon = WP_KNIFE;
	}
	bs->weaponnum = weapon;
	trap_EA_SelectWeapon(bs->client, weapon);
	// the middle of a pane, eye height on a door or a boarded up window
	for (i = 0; i < 2; i++)
		aim[i] = Com_Clamp(ent->r.absmin[i] + 2, ent->r.absmax[i] - 2, bs->origin[i]);
	if (ent->r.absmax[2] - ent->r.absmin[2] > 64)
		aim[2] = Com_Clamp(ent->r.absmin[2] + 8, ent->r.absmax[2] - 8, bs->eye[2]);
	else
		aim[2] = (ent->r.absmin[2] + ent->r.absmax[2]) * 0.5f;
	VectorSubtract(aim, bs->eye, dir);
	vectoangles(dir, bs->ideal_viewangles);
	VectorCopy(bs->ideal_viewangles, bs->viewangles);
	trap_EA_View(bs->client, bs->viewangles);
	if (bot_br_debug.integer > 1)
		G_Printf("BRSHOOT %d ent=%d (%.0f %.0f %.0f)-(%.0f %.0f %.0f) c=%x health=%d aim=(%.0f %.0f %.0f) wp=%d ws=%d wt=%d btn=%x ammo=%d\n", bs->client, entnum, ent->r.absmin[0], ent->r.absmin[1], ent->r.absmin[2], ent->r.absmax[0], ent->r.absmax[1], ent->r.absmax[2], ent->r.contents, ent->health,
			aim[0], aim[1], aim[2], bs->cur_ps.weapon, bs->cur_ps.weaponstate, bs->cur_ps.weaponTime, bs->lastucmd.buttons, bs->cur_ps.ammo[bs->cur_ps.weapon]);
	// the muzzle sits out in front of the eye, past a pane right up close
	if (weapon != WP_KNIFE && BotBR_DistToBox2D(bs->origin, ent->r.absmin, ent->r.absmax) < BR_SHOOT_CLEAR) {
		dir[2] = 0;
		VectorNormalize(dir);
		VectorNegate(dir, dir);
		trap_EA_Move(bs->client, dir, 200);
		return qtrue;
	}
	// pistols fire once a press, so let go in between
	if (bs->cur_ps.weapon == weapon && bs->cur_ps.weaponTime <= 0 && !(bs->lastucmd.buttons & BUTTON_ATTACK))
		trap_EA_Attack(bs->client);
	return qtrue;
}

/*
The routing's map ignores breakables, so it sends bots through glass and
boarded up windows; the movement code notices some of them, but not a
robber off the map or one running with the gold: one that hasn't got
anywhere for a second and is up against a breakable goes at it
*/
static qboolean BotBR_ShootObstacle(bot_state_t *bs) {
	static const vec3_t mins = { -15, -15, -6 }, maxs = { 15, 15, 32 };
	vec3_t dir, end;
	trace_t tr;

	if (Distance(bs->origin, bs->br_blockPos) > 24 || bs->enemy >= 0 || bs->br_state != BRS_NONE) {
		VectorCopy(bs->origin, bs->br_blockPos);
		bs->br_blockTime = FloatTime();
		return qfalse;
	}
	if (FloatTime() - bs->br_blockTime < 1.0f)
		return qfalse;
	AngleVectors(bs->viewangles, dir, NULL, NULL);
	dir[2] = 0;
	VectorNormalize(dir);
	VectorMA(bs->origin, 48, dir, end);
	trap_Trace(&tr, bs->origin, mins, maxs, end, bs->entitynum, MASK_PLAYERSOLID);
	if (tr.fraction >= 1.0f)
		return qfalse;
	return BotBR_HitBreakable(bs, tr.entityNum);
}
/*
The routing's map sometimes stops short of the floor in front of a safe;
from the nearest spot it knows, walk the last bit straight in when nothing
is in the way
*/
/*
Walk straight to a spot off the routing's map, when nothing's in the way
*/
static qboolean BotBR_WalkTo(bot_state_t *bs, const vec3_t point) {
	// steps and floor seams don't count as being in the way
	static const vec3_t mins = { -15, -15, -6 }, maxs = { 15, 15, 32 };
	vec3_t target, dir;
	trace_t tr;
	float dist;

	// on another floor isn't a straight walk away
	if (fabs(point[2] - bs->origin[2]) > 48)
		return qfalse;
	VectorCopy(point, target);
	target[2] = bs->origin[2];
	VectorSubtract(target, bs->origin, dir);
	dist = VectorNormalize(dir);
	if (dist < 12 || dist > 160)
		return qfalse;
	trap_Trace(&tr, bs->origin, mins, maxs, target, bs->entitynum, MASK_PLAYERSOLID);
	if (tr.fraction < 1.0f || tr.startsolid)
		return qfalse;
	g_entities[bs->client].client->botIgnoreClipUntil = level.time + 500;
	trap_EA_Move(bs->client, dir, dist > 48 ? 400 : 200);
	if (bs->enemy < 0)
		vectoangles(dir, bs->ideal_viewangles);
	return qtrue;
}

static void BotBR_StepToFront(bot_state_t *bs) {
	if (bs->br_state != BRS_NONE || bs->br_frontTime < FloatTime() - 1.0f || bs->enemy >= 0 ||
		!BotBR_HasDynamite(&bs->cur_ps) || bs->cur_ps.powerups[PW_GOLD])
		return;
	BotBR_WalkTo(bs, bs->br_front);
}

/*
The gold in an opened vault may lie a little way off the nearest spot the
routing knows; once there, walk straight onto it
*/
static void BotBR_StepToGold(bot_state_t *bs) {
	// steps and floor seams don't count as being in the way
	static const vec3_t mins = { -15, -15, -6 }, maxs = { 15, 15, 32 };
	int i;

	if (bs->cur_ps.powerups[PW_GOLD] || bs->br_state != BRS_NONE)
		return;
	for (i = 0; i < br.numVaults; i++) {
		brVault_t *vault = &br.vaults[i];
		gentity_t *gold = &g_entities[vault->money];
		vec3_t target, dir;
		trace_t tr;
		float dist;

		if (!gold->inuse || !gold->r.linked || (gold->r.svFlags & SVF_NOCLIENT) || !BotBR_VaultOpen(vault))
			continue;
		// no spot the routing knows has the gold in a straight step: walk
		// a searched way to it
		{
			vec3_t stand;
			BotBR_GoldStand(vault, stand);
		}
		if (!vault->standOk && Distance(bs->origin, gold->r.currentOrigin) < BR_GRID * (BR_GRID_HALF - 2)) {
			if (bs->br_outFor != 2 + i || (bs->br_outLen <= 0 && bs->br_outTime < FloatTime())) {
				vec3_t gmins, gmaxs;
				VectorAdd(gold->r.currentOrigin, tv(-16, -16, -24), gmins);
				VectorAdd(gold->r.currentOrigin, tv(16, 16, 24), gmaxs);
				bs->br_outFor = 2 + i;
				bs->br_outTime = FloatTime() + 2.0f;
				bs->br_outLen = BotBR_GridSearch(bs->origin, bs->entitynum, gmins, gmaxs, NULL, bs->br_outPath, BR_OUT_PATH);
				if (bot_br_debug.integer)
					G_Printf("BRGOLDWALK %d pos=(%.0f %.0f %.0f) vault=%d steps=%d\n", bs->client, bs->origin[0],
						bs->origin[1], bs->origin[2], i, bs->br_outLen);
			}
			if (bs->br_outLen > 0 && Distance(bs->origin, bs->br_outPath[bs->br_outLen - 1]) > 16 &&
				BotBR_FollowPath(bs, bs->br_outPath, bs->br_outLen))
				return;
			bs->br_outLen = 0;
		}
		if (fabs(gold->r.currentOrigin[2] - bs->origin[2]) > 64)
			continue;
		VectorCopy(gold->r.currentOrigin, target);
		target[2] = bs->origin[2];
		VectorSubtract(target, bs->origin, dir);
		dist = VectorNormalize(dir);
		if (dist < 4)
			continue;
		if (dist > BR_GOLD_STEP) {
			vec3_t stand;
			if (vault->hasFront && BotBR_GoldStand(vault, stand) && BotBR_WalkTo(bs, vault->front))
				return;
			continue;
		}
		trap_Trace(&tr, bs->origin, mins, maxs, target, bs->entitynum, MASK_PLAYERSOLID);
		if (bot_br_debug.integer > 1)
			G_Printf("BRGOLD %d pos=(%.0f %.0f %.0f) gold=(%.0f %.0f %.0f) frac=%.2f end=(%.0f %.0f %.0f) ent=%d %s startsolid=%d\n",
				bs->client, bs->origin[0], bs->origin[1], bs->origin[2], gold->r.currentOrigin[0],
				gold->r.currentOrigin[1], gold->r.currentOrigin[2], tr.fraction, tr.endpos[0], tr.endpos[1],
				tr.endpos[2], tr.entityNum, tr.entityNum < ENTITYNUM_WORLD ? g_entities[tr.entityNum].classname : "world",
				tr.startsolid);
		if (bot_br_debug.integer > 1) {
			int d;
			for (d = 0; d < vault->numDoors; d++) {
				gentity_t *de = &g_entities[vault->doors[d]];
				G_Printf("  door %d intact=%d contents=%x linked=%d health=%d takedamage=%d\n", vault->doors[d],
					BotBR_DoorIntact(vault->doors[d]), de->r.contents, de->r.linked, de->health, de->takedamage);
			}
		}
		// stopping just short is fine: picking it up only takes a touch
		if (!tr.startsolid && tr.fraction < 1.0f && Distance(tr.endpos, bs->origin) < 32) {
			// a ledge in front: jump up it if there's room above
			vec3_t up, uptarget;
			trace_t tr2;
			VectorCopy(bs->origin, up);
			up[2] += 44;
			VectorCopy(target, uptarget);
			uptarget[2] = up[2];
			trap_Trace(&tr2, up, mins, maxs, uptarget, bs->entitynum, MASK_PLAYERSOLID);
			if (!tr2.startsolid && (tr2.fraction >= 1.0f || Distance(tr2.endpos, uptarget) <= 24) &&
				Distance(tr2.endpos, up) > 32) {
				g_entities[bs->client].client->botIgnoreClipUntil = level.time + 500;
				trap_EA_Move(bs->client, dir, 400);
				trap_EA_Jump(bs->client);
				if (bs->enemy < 0)
					vectoangles(dir, bs->ideal_viewangles);
				return;
			}
		}
		if (tr.startsolid || (tr.fraction < 1.0f && Distance(tr.endpos, target) > 24)) {
			// through the blown door, from the routing's nearest spot
			vec3_t stand;
			if (vault->hasFront && BotBR_GoldStand(vault, stand) && BotBR_WalkTo(bs, vault->front))
				return;
			continue;
		}
		g_entities[bs->client].client->botIgnoreClipUntil = level.time + 500;
		trap_EA_Move(bs->client, dir, 400);
		if (bs->enemy < 0)
			vectoangles(dir, bs->ideal_viewangles);
		return;
	}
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
/*
A carrier the routing can't get out of where it took the gold (it stepped
into a vault the routing doesn't link back up) walks back the way it came
until the routing finds a way to an escape
*/
// is there a route to the escape from right around the bot? Off the
// routing's map the last area it knew may be one it has since left.
static qboolean BotBR_RouteNearby(bot_state_t *bs, brEscape_t *esc) {
	int areas[32], n, i;
	vec3_t mins, maxs;

	if (BotBR_TravelTime(bs, esc->point, esc->area) < BR_NO_ROUTE)
		return qtrue;
	VectorAdd(bs->origin, tv(-48, -48, -64), mins);
	VectorAdd(bs->origin, tv(48, 48, 32), maxs);
	n = trap_AAS_BBoxAreas(mins, maxs, areas, ARRAY_LEN(areas));
	for (i = 0; i < n; i++) {
		int t;
		if (!trap_AAS_AreaReachability(areas[i]))
			continue;
		t = areas[i] == esc->area ? 1 :
			trap_AAS_AreaTravelTimeToGoalArea(areas[i], bs->origin, esc->area, TFL_DEFAULT);
		if (t > 0 && t < BR_NO_ROUTE) {
			bs->br_lastArea = areas[i];
			return qtrue;
		}
	}
	return qfalse;
}

static qboolean BotBR_Backtrack(bot_state_t *bs) {
	brEscape_t *esc = BotBR_NearestEscape(bs);

	if (!esc || BotBR_RouteNearby(bs, esc)) {
		if (bs->br_backtrack)
			bs->br_fleeCrumb = 0;
		bs->br_backtrack = qfalse;
		bs->br_outLen = 0;
		return qfalse;
	}
	// walk to wherever the routing knows a way on: out through a blown
	// vault door botclipped off its map, or up out of a pit it only knows
	// how to drop into
	if (bs->br_outFor != 1 || (bs->br_outLen <= 0 && bs->br_outTime < FloatTime())) {
		bs->br_outFor = 1;
		bs->br_outTime = FloatTime() + 2.0f;
		bs->br_outLen = BotBR_GridSearch(bs->origin, bs->entitynum, vec3_origin, vec3_origin, esc,
			bs->br_outPath, BR_OUT_PATH);
		if (bot_br_debug.integer)
			G_Printf("BROUT %d pos=(%.0f %.0f %.0f) steps=%d\n", bs->client, bs->origin[0], bs->origin[1],
				bs->origin[2], bs->br_outLen);
	}
	if (bs->br_outLen > 0) {
		if (Distance(bs->origin, bs->br_outPath[bs->br_outLen - 1]) > 24 &&
			BotBR_FollowPath(bs, bs->br_outPath, bs->br_outLen))
			return qtrue;
		// at its end with still no route, or lost it
		bs->br_outLen = 0;
	}
	if (!bs->br_backtrack) {
		if (bs->br_trailCount < 2)
			return qfalse;
		bs->br_backtrack = qtrue;
		bs->br_fleeCrumb = bs->br_trailCount;
		bs->br_fleeStep = 1;
	}
	if (bs->br_fleeStep >= bs->br_fleeCrumb) {
		// back at the start of the trail and still no way: start over
		bs->br_backtrack = qfalse;
		bs->br_fleeCrumb = 0;
		return qfalse;
	}
	// don't lay new trail over the one being followed
	bs->br_trailTime = FloatTime() + 0.5f;
	g_entities[bs->client].client->botIgnoreClipUntil = level.time + 300;
	if (bot_br_debug.integer > 1)
		G_Printf("BRBACK %d pos=(%.0f %.0f %.0f) step=%d/%d\n", bs->client, bs->origin[0], bs->origin[1],
			bs->origin[2], bs->br_fleeStep, bs->br_fleeCrumb);
	BotBR_MoveToRetreat(bs);
	return qtrue;
}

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

	if (bs->cur_ps.powerups[PW_GOLD]) {
		bs->br_state = BRS_NONE;
		if (BotBR_Backtrack(bs))
			return;
		BotBR_FinishEscape(bs);
	} else {
		bs->br_backtrack = qfalse;
	}
	if (BotBR_ShootObstacle(bs))
		return;
	BotBR_Unstick(bs);

	// lighting our own stick is the one time to stand next to dynamite
	if (bs->br_state != BRS_EQUIP && bs->br_state != BRS_LIGHT && bs->br_state != BRS_RELEASE &&
		BotBR_Flee(bs))
		return;

	BotBR_StepToGold(bs);
	BotBR_CheckBreach(bs);
	BotBR_StepToFront(bs);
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
		BotBR_BlastPoint(bs, bs->br_door, dir);
		VectorSubtract(dir, bs->eye, dir);
		vectoangles(dir, angles);
		VectorCopy(angles, bs->ideal_viewangles);
		VectorCopy(angles, bs->viewangles);
		trap_EA_View(bs->client, bs->viewangles);
		if (bs->br_state == BRS_RELEASE) {
			// the stick leaves the hand 460ms after the press; a jump
			// peaks about 340ms after takeoff
			if (bs->br_jumpThrow == 1 && elapsed >= 0.12f) {
				trap_EA_Jump(bs->client);
				bs->br_jumpThrow = 2;
			}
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
				G_Printf("BRTHROW %d t=%d jump=%d at=(%.0f %.0f %.0f) blast=(%.0f %.0f %.0f) retreat=(%.0f %.0f %.0f) trail=%d\n", bs->client, level.time, bs->br_jumpThrow,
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
			BotBR_DoorSurvived(bs->br_door);
			bs->br_state = BRS_NONE;
			bs->br_nextBreach = FloatTime() + 1.0f;
		}
		break;
	}
}

/*
==================
Learned choice of what to do

Every couple of seconds a bot that isn't busy with dynamite or the gold
picks one of a few options from what it knows about the round, using a
small neural network per team trained by self-play (scripts/train-br-
policy.py). The scripted code above and below carries the option out. The
weights come from botfiles/br_policy.txt; without that file, or with
bot_br_policy 0, bots always take the scripted objective. The default,
bot_br_policy 3, uses it for defenders only: the scripted robbers rob the
bank more reliably than the learned ones.
==================
*/

enum {
	BRO_OBJECTIVE,		// the scripted plan: breach, take the gold, guard
	BRO_COVER,			// robber: hang back covering the door / defender: watch the escapes
	BRO_HUNT,			// go after the nearest enemy
	BRO_REGROUP,		// robber: stay with the nearest teammate / defender: go to the gold
	BRO_NUM
};

#define BRP_FEATURES	16
#define BRP_HIDDEN		32
#define BRP_INTERVAL	2.0f

typedef struct {
	float	w1[BRP_HIDDEN][BRP_FEATURES];
	float	b1[BRP_HIDDEN];
	float	w2[BRO_NUM][BRP_HIDDEN];
	float	b2[BRO_NUM];
} brNet_t;

static struct {
	qboolean	loaded, tried;
	brNet_t		net[2];			// robbers, defenders
} brp;

// a new level: the file may have changed
static void BotBR_ForgetPolicy(void) {
	brp.tried = brp.loaded = qfalse;
}

static float BotBR_ParseFloat(char **p) {
	char *tok = COM_Parse(p);
	return atof(tok);
}

static void BotBR_LoadPolicy(void) {
	fileHandle_t f;
	int len, t, i, j;
	char *buf, *p;

	brp.tried = qtrue;
	brp.loaded = qfalse;
	len = trap_FS_FOpenFile("botfiles/br_policy.txt", &f, FS_READ);
	if (len <= 0 || !f) {
		if (f)
			trap_FS_FCloseFile(f);
		return;
	}
	buf = G_Alloc(len + 1);
	trap_FS_Read(buf, len, f);
	trap_FS_FCloseFile(f);
	buf[len] = 0;

	p = buf;
	// header: features hidden options
	if ((int)BotBR_ParseFloat(&p) != BRP_FEATURES || (int)BotBR_ParseFloat(&p) != BRP_HIDDEN ||
		(int)BotBR_ParseFloat(&p) != BRO_NUM) {
		G_Printf("botfiles/br_policy.txt doesn't match this build, ignoring it\n");
		return;
	}
	for (t = 0; t < 2; t++) {
		brNet_t *n = &brp.net[t];
		for (i = 0; i < BRP_HIDDEN; i++)
			for (j = 0; j < BRP_FEATURES; j++)
				n->w1[i][j] = BotBR_ParseFloat(&p);
		for (i = 0; i < BRP_HIDDEN; i++)
			n->b1[i] = BotBR_ParseFloat(&p);
		for (i = 0; i < BRO_NUM; i++)
			for (j = 0; j < BRP_HIDDEN; j++)
				n->w2[i][j] = BotBR_ParseFloat(&p);
		for (i = 0; i < BRO_NUM; i++)
			n->b2[i] = BotBR_ParseFloat(&p);
	}
	brp.loaded = qtrue;
	G_Printf("Bank Robbery bots: loaded the learned policy\n");
}

// nearest living enemy, and how many enemies and teammates are close by
static int BotBR_Surroundings(bot_state_t *bs, float *enemyDist, int *enemiesNear, int *matesNear) {
	int i, best = -1;
	int team = g_entities[bs->client].client->sess.sessionTeam;

	*enemyDist = 4000;
	*enemiesNear = *matesNear = 0;
	for (i = 0; i < level.maxclients; i++) {
		float d;
		if (i == bs->client || !BotBR_ClientAlive(i))
			continue;
		d = Distance(g_entities[i].client->ps.origin, bs->origin);
		if (g_entities[i].client->sess.sessionTeam == team) {
			if (d < 500)
				(*matesNear)++;
			continue;
		}
		if (d < 800)
			(*enemiesNear)++;
		if (d < *enemyDist) {
			*enemyDist = d;
			best = i;
		}
	}
	return best;
}

static void BotBR_Features(bot_state_t *bs, float *f) {
	int i, team = g_entities[bs->client].client->sess.sessionTeam;
	int mates = 0, enemies = 0, matesAlive = 0, enemiesAlive = 0, enemiesNear, matesNear, carrier;
	float enemyDist, elapsed, roundLen;
	qboolean anyOpen = qfalse;
	brVault_t *vault;
	brEscape_t *esc;

	for (i = 0; i < level.maxclients; i++) {
		gentity_t *ent = &g_entities[i];
		if (!ent->inuse || !ent->client || ent->client->pers.connected != CON_CONNECTED)
			continue;
		if (ent->client->sess.sessionTeam == team) {
			mates++;
			matesAlive += BotBR_ClientAlive(i);
		} else if (ent->client->sess.sessionTeam == TEAM_RED || ent->client->sess.sessionTeam == TEAM_BLUE) {
			enemies++;
			enemiesAlive += BotBR_ClientAlive(i);
		}
	}
	for (i = 0; i < br.numVaults; i++)
		anyOpen |= BotBR_VaultOpen(&br.vaults[i]);
	BotBR_Surroundings(bs, &enemyDist, &enemiesNear, &matesNear);
	carrier = BotBR_GoldCarrier();
	roundLen = MAX(trap_Cvar_VariableValue("g_roundtime") * 60.0f, 1);
	elapsed = (level.time - g_roundstarttime) * 0.001f;
	vault = BotBR_TargetVault(bs);
	esc = BotBR_NearestEscape(bs);

	f[0] = bs->cur_ps.stats[STAT_HEALTH] / 100.0f;
	f[1] = bs->cur_ps.ammo[WP_DYNAMITE] * 0.5f;
	f[2] = mates ? (float)matesAlive / mates : 0;
	f[3] = enemies ? (float)enemiesAlive / enemies : 0;
	f[4] = Com_Clamp(0, 1, elapsed / roundLen);
	f[5] = anyOpen;
	f[6] = carrier >= 0 && g_entities[carrier].client->sess.sessionTeam == team;
	f[7] = carrier >= 0 && g_entities[carrier].client->sess.sessionTeam != team;
	f[8] = enemyDist / 2000.0f;
	f[9] = vault ? Distance(bs->origin, vault->origin) / 2000.0f : 1;
	f[10] = esc ? Distance(bs->origin, esc->point) / 3000.0f : 1;
	f[11] = matesNear / 3.0f;
	f[12] = enemiesNear / 3.0f;
	f[13] = bs->enemy >= 0;
	f[14] = carrier >= 0 ? Distance(bs->origin, g_entities[carrier].client->ps.origin) / 2000.0f : 1;
	f[15] = 1;	// bias
}

static int BotBR_ChooseOption(bot_state_t *bs) {
	brNet_t *n = &brp.net[BotBR_IsRobber(bs) ? 0 : 1];
	float f[BRP_FEATURES], h[BRP_HIDDEN], logits[BRO_NUM], prob[BRO_NUM];
	float maxl = -1e9f, sum = 0, temp = bot_br_explore.value, r;
	int i, j, choice = BRO_OBJECTIVE;

	BotBR_Features(bs, f);
	for (i = 0; i < BRP_HIDDEN; i++) {
		float a = n->b1[i];
		for (j = 0; j < BRP_FEATURES; j++)
			a += n->w1[i][j] * f[j];
		h[i] = tanh(a);
	}
	for (i = 0; i < BRO_NUM; i++) {
		logits[i] = n->b2[i];
		for (j = 0; j < BRP_HIDDEN; j++)
			logits[i] += n->w2[i][j] * h[j];
		if (logits[i] > maxl) {
			maxl = logits[i];
			choice = i;
		}
	}
	// softmax; sampled while training, the likeliest option otherwise
	for (i = 0; i < BRO_NUM; i++) {
		prob[i] = exp(logits[i] - maxl);
		sum += prob[i];
	}
	for (i = 0; i < BRO_NUM; i++)
		prob[i] /= sum;
	if (temp > 0) {
		r = random();
		for (choice = 0; choice < BRO_NUM - 1; choice++) {
			r -= prob[choice];
			if (r < 0)
				break;
		}
	}
	if (bot_br_record.integer) {
		char line[512];
		Com_sprintf(line, sizeof(line), "BRDEC %d %c %d %.4f", bs->client, BotBR_IsRobber(bs) ? 'R' : 'D',
			choice, prob[choice]);
		for (i = 0; i < BRP_FEATURES - 1; i++)
			Q_strcat(line, sizeof(line), va(" %.3f", f[i]));
		G_Printf("%s\n", line);
	}
	return choice;
}

/*
The option the bot follows now; the scripted objective while it is busy
with dynamite or the gold, or when there's no policy
*/
static int BotBR_Option(bot_state_t *bs) {
	// bot_br_policy 2 and 3 give it to one side only, to compare
	if (!bot_br_policy.integer || g_gametype.integer != GT_BR ||
		(bot_br_policy.integer == 2 && !BotBR_IsRobber(bs)) ||
		(bot_br_policy.integer == 3 && BotBR_IsRobber(bs)))
		return BRO_OBJECTIVE;
	if (!brp.tried)
		BotBR_LoadPolicy();
	if (!brp.loaded)
		return BRO_OBJECTIVE;
	if (bs->cur_ps.powerups[PW_GOLD] || bs->br_state != BRS_NONE || bs->br_fleeUntil > FloatTime())
		return BRO_OBJECTIVE;
	if (bs->br_optionTime < FloatTime() || bs->br_optionTime > FloatTime() + BRP_INTERVAL * 2) {
		bs->br_option = BotBR_ChooseOption(bs);
		bs->br_optionTime = FloatTime() + BRP_INTERVAL;
	}
	return bs->br_option;
}

// carry out a non-scripted option; qfalse falls back to the objective
static qboolean BotBR_OptionGoal(bot_state_t *bs, int option, bot_goal_t *goal) {
	float enemyDist;
	int enemiesNear, matesNear, i, best = -1;
	float bestDist = 1e9f;
	vec3_t p;

	switch (option) {
	case BRO_HUNT:
		i = BotBR_Surroundings(bs, &enemyDist, &enemiesNear, &matesNear);
		if (i < 0)
			return qfalse;
		VectorCopy(g_entities[i].client->ps.origin, p);
		return BotBR_SetGoal(goal, p, i);

	case BRO_REGROUP:
		if (!BotBR_IsRobber(bs)) {
			// defenders: to the gold, wherever it is
			int carrier = BotBR_GoldCarrier();
			if (carrier >= 0) {
				VectorCopy(g_entities[carrier].client->ps.origin, p);
				return BotBR_SetGoal(goal, p, carrier);
			}
			for (i = 0; i < br.numVaults; i++) {
				float d = Distance(bs->origin, br.vaults[i].approach);
				if (br.vaults[i].approachArea && d < bestDist) {
					bestDist = d;
					best = i;
				}
			}
			return best >= 0 && BotBR_SetGoal(goal, br.vaults[best].approach, -1);
		}
		// robbers: stick with the nearest teammate
		for (i = 0; i < level.maxclients; i++) {
			float d;
			if (i == bs->client || !BotBR_ClientAlive(i) ||
				g_entities[i].client->sess.sessionTeam != g_entities[bs->client].client->sess.sessionTeam)
				continue;
			d = Distance(g_entities[i].client->ps.origin, bs->origin);
			if (d < bestDist) {
				bestDist = d;
				best = i;
			}
		}
		if (best < 0)
			return qfalse;
		if (bestDist < 150)
			return BotBR_SetGoal(goal, bs->origin, -1);
		VectorCopy(g_entities[best].client->ps.origin, p);
		return BotBR_SetGoal(goal, p, best);

	case BRO_COVER:
		if (!BotBR_IsRobber(bs)) {
			brEscape_t *esc;
			if (!br.numEscapes)
				return qfalse;
			esc = &br.escapes[bs->client % br.numEscapes];
			return BotBR_SetGoal(goal, esc->point, -1);
		}
		{
			brVault_t *vault = BotBR_TargetVault(bs);
			vec3_t stand;
			int door, ordinal = BotBR_TeamOrdinal(bs, NULL);
			if (!vault || BotBR_VaultOpen(vault) || (door = BotBR_DoorToBreach(bs, vault, stand)) < 0)
				return qfalse;
			BotBR_DoorFront(door, bs->origin, 320, (ordinal % 2 ? 1 : -1) * (64 + 48 * (ordinal / 2)), p);
			return BotBR_SetGoal(goal, p, -1) &&
				BotBR_TravelTime(bs, goal->origin, goal->areanum) < BR_NO_ROUTE;
		}
	}
	return qfalse;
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
	int carrier, gold, door, ordinal, count, option;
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

	option = BotBR_Option(bs);
	if (option != BRO_OBJECTIVE && BotBR_OptionGoal(bs, option, goal))
		return qtrue;

	ordinal = BotBR_TeamOrdinal(bs, &count);

	// a teammate has the gold: tag along behind; running ahead to the
	// escape only plugs the way in for the carrier
	carrier = BotBR_GoldCarrier();
	if (carrier >= 0) {
		vec3_t corigin;
		VectorCopy(g_entities[carrier].client->ps.origin, corigin);
		if (Distance(bs->origin, corigin) > 160)
			return BotBR_SetGoal(goal, corigin, carrier);
		return BotBR_SetGoal(goal, bs->origin, -1);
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

	if (BotBR_HasDynamite(&bs->cur_ps) && BotBR_IsBreacher(bs, door, stand)) {
		BotBR_DoorToBreachFront(bs, vault, stand, bs->br_front);
		bs->br_frontTime = FloatTime();
		return BotBR_SetGoal(goal, stand, -1);
	}

	// someone else breaches: cover them from a little way back
	BotBR_DoorFront(door, bs->origin, 260, (ordinal % 2 ? 1 : -1) * (64 + 48 * (ordinal / 2)), p);
	if (BotBR_SetGoal(goal, p, -1) && BotBR_TravelTime(bs, goal->origin, goal->areanum) < BR_NO_ROUTE)
		return qtrue;
	if (Distance(bs->origin, stand) < 450)
		return BotBR_SetGoal(goal, bs->origin, -1);
	return BotBR_SetGoal(goal, stand, -1);
}

static qboolean BotBR_DefenderGoal(bot_state_t *bs, bot_goal_t *goal) {
	int carrier, ordinal, count, i, numOpen = 0, option;
	brVault_t *open[BR_MAX_VAULTS];
	brEscape_t *esc;
	vec3_t p;

	if (bs->br_fleeUntil > FloatTime() && BotBR_SetGoal(goal, bs->br_retreat, -1))
		return qtrue;

	option = BotBR_Option(bs);
	if (option != BRO_OBJECTIVE && BotBR_OptionGoal(bs, option, goal))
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
			vec3_t mins, maxs;
			VectorSet(mins, ent->r.currentOrigin[0] - 96, ent->r.currentOrigin[1] - 96, ent->r.currentOrigin[2] - 96);
			VectorSet(maxs, ent->r.currentOrigin[0] + 96, ent->r.currentOrigin[1] + 96, ent->r.currentOrigin[2] + 64);
			if (BotBR_ApproachPoint(ent->r.currentOrigin, mins, maxs, p) && BotBR_SetGoal(goal, p, i))
				return qtrue;
		}
	}
	if (numOpen) {
		brVault_t *vault = open[ordinal % numOpen];
		VectorCopy(vault->approach, p);
		// don't all stand on it
		p[0] += (ordinal % 3 - 1) * 64;
		p[1] += ((ordinal / 3) % 3 - 1) * 64;
		if (BotBR_SetGoal(goal, p, -1) && BotBR_TravelTime(bs, goal->origin, goal->areanum) < BR_NO_ROUTE)
			return qtrue;
		if (vault->approachArea)
			return BotBR_SetGoal(goal, vault->approach, -1);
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
		return vault->approachArea && BotBR_SetGoal(goal, vault->approach, -1);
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
		if (ok)
			VectorCopy(goal->origin, bs->br_goal);
		if (bot_br_debug.integer && bs->br_debugTime < FloatTime()) {
			bs->br_debugTime = FloatTime() + (bot_br_debug.integer > 2 ? 0.25f : 2.0f);
			G_Printf("BRGOAL %d %s t=%.1f pos=(%.0f %.0f %.0f) ok=%d goal=(%.0f %.0f %.0f) area=%d ent=%d state=%d door=%d dyn=%d gold=%d enemy=%d\n",
				bs->client, BotBR_IsRobber(bs) ? "R" : "D", (level.time - level.startTime) / 1000.0f, bs->origin[0], bs->origin[1], bs->origin[2],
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
	trap_Cvar_Register(&bot_br_hide, "bot_br_hide", "0", 0);
	trap_Cvar_Register(&bot_br_policy, "bot_br_policy", "3", 0);
	trap_Cvar_Register(&bot_br_explore, "bot_br_explore", "0", 0);
	trap_Cvar_Register(&bot_br_record, "bot_br_record", "0", 0);
}

void BotBR_UpdateCvars(void) {
	trap_Cvar_Update(&bot_br_objectives);
	trap_Cvar_Update(&bot_br_debug);
	trap_Cvar_Update(&bot_br_policy);
	trap_Cvar_Update(&bot_br_explore);
	trap_Cvar_Update(&bot_br_record);
	trap_Cvar_Update(&bot_br_hide);
}
