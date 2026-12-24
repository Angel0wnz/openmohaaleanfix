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

// lagcomp.h: community patch, server-side lag compensation for bullets.
//
// Stock servers trace a bullet against where everyone is when the shot
// arrives, so with ping a moving target has to be led. With g_lagcomp 1 the
// server keeps the last ~1.6 s of every player's position and pose, and for
// a bullet it briefly puts the other players back where the shooter saw them
// (the time his command carries), traces, and puts them back.

#pragma once

class Entity;

void G_LagCompReset(void);
void G_LagCompRecord(void);
void G_LagCompBegin(Entity *shooter);
void G_LagCompEnd(void);
void G_LagCompAimProbe(Entity *shooter, const vec3_t vEye, const vec3_t vFwd);
