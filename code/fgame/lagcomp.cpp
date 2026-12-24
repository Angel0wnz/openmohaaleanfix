/*
===========================================================================
Copyright (C) 2026 the OpenMoHAA team

This file is part of OpenMoHAA source code.

OpenMoHAA source code is free software; you can redistribute it
and/or modify it under the terms of the GNU General Public License as
published by the Free Software Foundation; either version 2 of the License,
or (at your option) any later version.

OpenMoHAA source code is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with OpenMoHAA source code; if not, write to the Free Software
Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
===========================================================================
*/

// lagcomp.cpp: community patch, server-side lag compensation for bullets.
// See lagcomp.h.

#include "g_local.h"
#include "entity.h"
#include "player.h"
#include "lagcomp.h"

#define LAGCOMP_FRAMES 64 // 1.6 s at sv_fps 40

typedef struct {
    int         time; // level.svsTime of the frame (0 = empty)
    qboolean    valid;
    vec3_t      origin;
    vec3_t      angles;  // r.currentAngles
    vec3_t      sangles; // s.angles
    vec3_t      mins;
    vec3_t      maxs;
    frameInfo_t frameInfo[MAX_FRAMEINFOS];
    float       actionWeight;
    int         bone_tag[NUM_BONE_CONTROLLERS];
    vec3_t      bone_angles[NUM_BONE_CONTROLLERS];
    quat_t      bone_quat[NUM_BONE_CONTROLLERS];
} lagFrame_t;

static lagFrame_t s_history[MAX_CLIENTS][LAGCOMP_FRAMES];
static int        s_head[MAX_CLIENTS];
static lagFrame_t s_saved[MAX_CLIENTS];
static qboolean   s_rewound[MAX_CLIENTS];
static qboolean   s_active;

static void LagComp_Store(gentity_t *edict, lagFrame_t *f)
{
    VectorCopy(edict->s.origin, f->origin);
    VectorCopy(edict->r.currentAngles, f->angles);
    VectorCopy(edict->s.angles, f->sangles);
    VectorCopy(edict->r.mins, f->mins);
    VectorCopy(edict->r.maxs, f->maxs);
    memcpy(f->frameInfo, edict->s.frameInfo, sizeof(f->frameInfo));
    f->actionWeight = edict->s.actionWeight;
    memcpy(f->bone_tag, edict->s.bone_tag, sizeof(f->bone_tag));
    memcpy(f->bone_angles, edict->s.bone_angles, sizeof(f->bone_angles));
    memcpy(f->bone_quat, edict->s.bone_quat, sizeof(f->bone_quat));
}

static void LagComp_Apply(gentity_t *edict, const lagFrame_t *f, const vec3_t origin)
{
    VectorCopy(origin, edict->s.origin);
    VectorCopy(f->angles, edict->r.currentAngles);
    VectorCopy(f->sangles, edict->s.angles);
    VectorCopy(f->mins, edict->r.mins);
    VectorCopy(f->maxs, edict->r.maxs);
    memcpy(edict->s.frameInfo, f->frameInfo, sizeof(f->frameInfo));
    edict->s.actionWeight = f->actionWeight;
    memcpy(edict->s.bone_tag, f->bone_tag, sizeof(f->bone_tag));
    memcpy(edict->s.bone_angles, f->bone_angles, sizeof(f->bone_angles));
    memcpy(edict->s.bone_quat, f->bone_quat, sizeof(f->bone_quat));

    gi.linkentity(edict);
    // the hitbox pose is cached per frame; make it pose again from this state
    level.skel_index[edict->s.number] = -1;
}

static qboolean LagComp_IsTarget(gentity_t *edict)
{
    Player *p;

    if (!edict->inuse || !edict->client || !edict->entity) {
        return qfalse;
    }
    if (!edict->entity->IsSubclassOfPlayer()) {
        return qfalse;
    }
    p = static_cast<Player *>(edict->entity);
    if (p->IsDead() || p->IsSpectator() || !edict->r.contents || !edict->tiki) {
        return qfalse;
    }
    return qtrue;
}

void G_LagCompReset(void)
{
    memset(s_history, 0, sizeof(s_history));
    memset(s_head, 0, sizeof(s_head));
    memset(s_rewound, 0, sizeof(s_rewound));
    s_active = qfalse;
}

/*
==============
G_LagCompRecord

End of every server frame: remember where each player is and how he is posed,
as sent to the clients in this frame's snapshot.
==============
*/
void G_LagCompRecord(void)
{
    int i;

    if (!((g_lagcomp && g_lagcomp->integer) || (g_lagcomp_debug && g_lagcomp_debug->integer))
        || g_gametype->integer == GT_SINGLE_PLAYER) {
        return;
    }

    for (i = 0; i < game.maxclients && i < MAX_CLIENTS; i++) {
        gentity_t  *edict = &g_entities[i];
        lagFrame_t *f;

        s_head[i] = (s_head[i] + 1) % LAGCOMP_FRAMES;
        f         = &s_history[i][s_head[i]];

        f->time  = level.svsTime;
        f->valid = LagComp_IsTarget(edict);
        if (f->valid) {
            LagComp_Store(edict, f);
        }
    }
}

/*
==============
G_LagCompBegin

Put every other player back where the shooter saw them. Must be paired with
G_LagCompEnd right after the trace.
==============
*/
void G_LagCompBegin(Entity *shooter)
{
    Player *pShooter;
    int     iTarget;
    int     iMax;
    int     i, k;
    int     iRewound = 0;

    if (s_active) {
        return;
    }
    if (!g_lagcomp || !g_lagcomp->integer || g_gametype->integer == GT_SINGLE_PLAYER) {
        return;
    }
    if (!shooter || !shooter->IsSubclassOfPlayer() || !shooter->edict->client) {
        return;
    }
    if (shooter->edict->r.svFlags & SVF_BOT) {
        return;
    }

    pShooter = static_cast<Player *>(shooter);

    if (g_lagcomp_minping && g_lagcomp_minping->integer > 0) {
        // Ping band: players at or under minping get nothing (the stock
        // g_smoothClients prediction already covers them). Above it, only the
        // part of the ping over minping is made up, and ping counts up to
        // maxping at most.
        int iPing    = pShooter->client->ps.ping;
        int iMaxPing = g_lagcomp_maxping ? g_lagcomp_maxping->integer : 150;

        if (iPing <= g_lagcomp_minping->integer) {
            return;
        }
        if (iMaxPing > 0 && iPing > iMaxPing) {
            iPing = iMaxPing;
        }
        iTarget = level.svsTime - (iPing - g_lagcomp_minping->integer);
        if (iTarget >= level.svsTime) {
            return;
        }
    } else {
        iTarget = pShooter->m_iLagCompCmdTime;
        if (iTarget <= 0 || iTarget >= level.svsTime) {
            return;
        }
    }

    iMax = g_lagcomp_max ? g_lagcomp_max->integer : 200;
    if (level.svsTime - iTarget > iMax) {
        iTarget = level.svsTime - iMax;
    }

    s_active = qtrue;

    for (i = 0; i < game.maxclients && i < MAX_CLIENTS; i++) {
        gentity_t        *edict = &g_entities[i];
        const lagFrame_t *a     = NULL; // last frame at or before the target time
        const lagFrame_t *b     = NULL; // first frame after it
        vec3_t            vOrg;

        if (edict == shooter->edict || !LagComp_IsTarget(edict)) {
            continue;
        }

        for (k = 0; k < LAGCOMP_FRAMES; k++) {
            const lagFrame_t *f = &s_history[i][(s_head[i] - k + LAGCOMP_FRAMES) % LAGCOMP_FRAMES];

            if (!f->time) {
                break;
            }
            if (f->time > iTarget) {
                b = f;
                continue;
            }
            a = f;
            break;
        }

        if (!a || !a->valid) {
            // wasn't alive/here at that time (just spawned): leave him where he is
            continue;
        }

        if (b && b->valid && b->time > a->time && Distance(a->origin, b->origin) < 256) {
            float frac = (float)(iTarget - a->time) / (float)(b->time - a->time);
            vOrg[0] = a->origin[0] + (b->origin[0] - a->origin[0]) * frac;
            vOrg[1] = a->origin[1] + (b->origin[1] - a->origin[1]) * frac;
            vOrg[2] = a->origin[2] + (b->origin[2] - a->origin[2]) * frac;
        } else {
            VectorCopy(a->origin, vOrg);
        }

        LagComp_Store(edict, &s_saved[i]);
        s_rewound[i] = qtrue;
        LagComp_Apply(edict, (b && b->valid && iTarget - a->time > b->time - iTarget) ? b : a, vOrg);
        iRewound++;
    }

    if (g_lagcomp_debug && g_lagcomp_debug->integer) {
        gi.Printf(
            "LAGCOMP %s: rewound %d player(s) by %d ms\n",
            pShooter->client->pers.netname,
            iRewound,
            level.svsTime - iTarget
        );
    }
}

void G_LagCompEnd(void)
{
    int i;

    if (!s_active) {
        return;
    }

    for (i = 0; i < MAX_CLIENTS; i++) {
        if (!s_rewound[i]) {
            continue;
        }
        s_rewound[i] = qfalse;
        LagComp_Apply(&g_entities[i], &s_saved[i], s_saved[i].origin);
    }

    s_active = qfalse;
}

/*
==============
LagComp_OriginAt

Where player i was at the given server time (from the history), or qfalse.
==============
*/
static qboolean LagComp_OriginAt(int i, int iTime, vec3_t out)
{
    const lagFrame_t *a = NULL;
    const lagFrame_t *b = NULL;
    int               k;

    for (k = 0; k < LAGCOMP_FRAMES; k++) {
        const lagFrame_t *f = &s_history[i][(s_head[i] - k + LAGCOMP_FRAMES) % LAGCOMP_FRAMES];

        if (!f->time) {
            break;
        }
        if (f->time > iTime) {
            b = f;
            continue;
        }
        a = f;
        break;
    }
    if (!a || !a->valid) {
        return qfalse;
    }
    if (b && b->valid && b->time > a->time && Distance(a->origin, b->origin) < 256) {
        float frac = (float)(iTime - a->time) / (float)(b->time - a->time);
        out[0]     = a->origin[0] + (b->origin[0] - a->origin[0]) * frac;
        out[1]     = a->origin[1] + (b->origin[1] - a->origin[1]) * frac;
        out[2]     = a->origin[2] + (b->origin[2] - a->origin[2]) * frac;
    } else {
        VectorCopy(a->origin, out);
    }
    return qtrue;
}

/*
==============
G_LagCompAimProbe

Debug (g_lagcomp_debug): for the player the shooter's crosshair is closest to,
print how far sideways the crosshair line passes from him if he were rewound
by 0, 25, 50 ... 200 ms. The rewind with the smallest number is where the
shooter really saw him, so it shows whether lag comp rewinds the right amount.
Works with g_lagcomp 0 too.
==============
*/
void G_LagCompAimProbe(Entity *shooter, const vec3_t vEye, const vec3_t vFwd)
{
    static const int steps = 9;
    Player          *pShooter;
    float            fwd2[2], len;
    int              i, d;
    int              iBest     = -1;
    float            fBestOff  = 1e9f;
    float            fBestDist = 0;
    float            offs[steps];
    float            bestOffs[steps];

    if (!g_lagcomp_debug || !g_lagcomp_debug->integer) {
        return;
    }
    if (!shooter || !shooter->IsSubclassOfPlayer() || !shooter->edict->client) {
        return;
    }
    pShooter = static_cast<Player *>(shooter);

    fwd2[0] = vFwd[0];
    fwd2[1] = vFwd[1];
    len     = sqrt(fwd2[0] * fwd2[0] + fwd2[1] * fwd2[1]);
    if (len < 0.1f) {
        return; // looking straight up or down
    }
    fwd2[0] /= len;
    fwd2[1] /= len;

    for (i = 0; i < game.maxclients && i < MAX_CLIENTS; i++) {
        gentity_t *edict = &g_entities[i];
        float      fMin  = 1e9f;
        float      fDist = 0;
        qboolean   bAny  = qfalse;

        if (edict == shooter->edict || !LagComp_IsTarget(edict)) {
            continue;
        }
        for (d = 0; d < steps; d++) {
            vec3_t org;
            float  dx, dy, along, side;

            offs[d] = -1;
            if (!LagComp_OriginAt(i, level.svsTime - d * 25, org)) {
                continue;
            }
            dx    = org[0] - vEye[0];
            dy    = org[1] - vEye[1];
            along = dx * fwd2[0] + dy * fwd2[1];
            if (along < 32) {
                continue;
            }
            side    = fabs(dx * fwd2[1] - dy * fwd2[0]);
            offs[d] = side;
            bAny    = qtrue;
            if (side < fMin) {
                fMin  = side;
                fDist = along;
            }
        }
        if (bAny && fMin < fBestOff) {
            fBestOff  = fMin;
            fBestDist = fDist;
            iBest     = i;
            memcpy(bestOffs, offs, sizeof(offs));
        }
    }

    if (iBest < 0 || fBestOff > 48) {
        return; // not aiming at anyone
    }

    {
        char line[256];
        int  bestD = 0;

        line[0] = 0;
        for (d = 0; d < steps; d++) {
            Q_strcat(line, sizeof(line), bestOffs[d] < 0 ? " -" : va(" %.0f", bestOffs[d]));
            if (bestOffs[d] >= 0 && bestOffs[d] <= bestOffs[bestD]) {
                bestD = d;
            }
        }
        gi.Printf(
            "LCAIM %s (ping %d) -> %s at %.0fu | cmd rewind %d ms | sideways miss at 0/25/50/.../200 ms:%s | best %d ms\n",
            pShooter->client->pers.netname,
            pShooter->client->ps.ping,
            g_entities[iBest].client->pers.netname,
            fBestDist,
            pShooter->m_iLagCompCmdTime > 0 ? level.svsTime - pShooter->m_iLagCompCmdTime : -1,
            line,
            bestD * 25
        );
    }
}
