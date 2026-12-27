//-----------------------------------------------------------------------------
// RadBots: Deathmatch bot AI for SiN 1.10 (GAME_API_VERSION 13)
//
// All bot state is stored outside edict_t and gclient_t so ABI struct sizes
// remain identical to stock SiN 1.10 (edict_t 0x224, gclient_t 0x398).
//-----------------------------------------------------------------------------

#ifndef __BOT_H__
#define __BOT_H__

#include "g_local.h"

extern cvar_t *b_number;
extern cvar_t *b_skill;
extern cvar_t *b_debug;

// Lifecycle hooks
void     Bot_InitGame( void );
void     Bot_LevelInit( void );
void     Bot_LevelShutdown( void );
void     Bot_RunFrame( void );

// Client slot hooks
qboolean Bot_IsBot( const edict_t *ent );
void     Bot_EvictForHuman( edict_t *ent );
void     Bot_OnClientDisconnect( edict_t *ent );

// Management & commands
qboolean Bot_Spawn( const char *name = NULL, float skillOverride = -1.0f );
qboolean Bot_RemoveByName( const char *name );
void     Bot_List( edict_t *requester );
qboolean Bot_ServerCommand( const char *cmd );
qboolean Bot_ClientCommand( edict_t *ent, const char *cmd );

#endif // __BOT_H__
