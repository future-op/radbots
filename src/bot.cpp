//-----------------------------------------------------------------------------
// RadBots: Deathmatch bot AI for SiN 1.10 (GAME_API_VERSION 13)
//
// Features:
//  - Fake clients in free slots (allocated top-down from maxclients..1 so
//    joining humans naturally take low slots; humans connecting into a bot
//    slot cleanly evict the bot).
//  - Full per-frame usercmd_t generation (move, aim, attack, jump, use,
//    respawn) with delta_angles compensation.
//  - Two-tier route-file-free navigation:
//      Tier 1: Uses SiN's native PathManager / info_pathnode (StandardMovePath)
//              whenever the map has path nodes.
//      Tier 2: In-memory runtime waypoint graph auto-seeded from map spawns,
//              items, and teleporters, expanded dynamically via player/bot
//              breadcrumbs, with A* pathfinding.
//      Plus local multi-ray feeler steering, jump-over-obstacle, door use,
//      ledge/lava avoidance, water/ladder climbing, and stuck recovery.
//  - Skill-scaled combat (b_skill 0..10, default 4): target acquisition,
//    projectile aim-leading (G_PredictPosition), smooth turn rate & aim error,
//    circle-strafing, range-aware weapon selection, splash self-damage safety
//    (prevents "cracked under the pressure" self-rocketing), and item seeking
//    for health, armor, weapons, and ammo.
//  - Redemption-style cvars & commands: b_number, b_skill, bot, botkill,
//    botlist (both server "sv ..." and client console forms).
//-----------------------------------------------------------------------------

#include "g_local.h"
#include "g_main.h"
#include "g_spawn.h"
#include "g_utils.h"
#include "player.h"
#include "sentient.h"
#include "weapon.h"
#include "item.h"
#include "health.h"
#include "armor.h"
#include "ammo.h"
#include "doors.h"
#include "misc.h"
#include "navigate.h"
#include "trigger.h"

#include <stdio.h>
qboolean Bot_IsBot( const edict_t *ent );
static void Bot_DebugLog( const char *msg )
{
   FILE *f = fopen( "radbots/radbots_debug.txt", "a" );
   if ( !f ) f = fopen( "radbots_debug.txt", "a" );
   if ( !f ) return;
   fprintf( f, "%.2f %s\n", level.time, msg );
   fclose( f );
}

static void (*s_real_unicast)( edict_t *ent, qboolean reliable ) = NULL;
static void Bot_SafeUnicast( edict_t *ent, qboolean reliable )
{
   if ( ent && Bot_IsBot( ent ) )
   {
      return;
   }
   if ( s_real_unicast )
      s_real_unicast( ent, reliable );
}

#include "path.h"
#include "bot.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

//-----------------------------------------------------------------------------
// Cvars
//-----------------------------------------------------------------------------
cvar_t *b_number = NULL;
cvar_t *b_skill  = NULL;
cvar_t *b_debug  = NULL;
cvar_t *b_chatter = NULL;         // 1 = bots trash talk (default on)
cvar_t *b_chatter_chance = NULL;  // 0..100 percent chance per trigger

//-----------------------------------------------------------------------------
// Constants & Roster
//-----------------------------------------------------------------------------
#define BOT_MAX_WAYPOINTS       4096
#define BOT_MAX_WP_LINKS        32
#define BOT_WP_MAX_LINK_DIST    384.0f
#define BOT_WP_MIN_SPACING      112.0f
#define BOT_WP_MAX_PATH_LEN     192

#define BOT_WP_FLAG_TELEPORT    1
#define BOT_WP_FLAG_ITEM        2
#define BOT_WP_FLAG_SPAWN       4
#define BOT_WP_FLAG_LADDER      8
#define BOT_WP_FLAG_LIFT        16
#define BOT_WP_FLAG_JUMPPAD     32

static const char *s_botNames[] =
{
   "JC_Blade",
   "Elexis",
   "SinTek_01",
   "HardCorps",
   "Vortex",
   "Razor",
   "Kestrel",
   "Banshee",
   "Specter",
   "Warden",
   "Goliath",
   "Nyx",
   "Vector",
   "Mantis",
   "Cipher",
   "Nova",
   "Valkyrie",
   "Riptide",
   "Cobalt",
   "Striker"
};
static const int s_numBotNames = ( int )( sizeof( s_botNames ) / sizeof( s_botNames[ 0 ] ) );

// Looks taken from Redemption's botnames.cfg on this install. All three models are
// cached by global/players0.scr, and every skin texture is in base/pak0.sin.
// Ordered so consecutive picks alternate between models.
struct BotLook
{
   const char *model;
   const char *skin;
};

static const BotLook s_botLooks[] =
{
   { "pl_blade",  "street_blade"   },
   { "pl_elexis", "elexis_base"    },
   { "pl_jc",     "jc_base"        },
   { "pl_blade",  "blade_biker"    },
   { "pl_elexis", "elexis_base3"   },
   { "pl_jc",     "jc_base4"       },
   { "pl_blade",  "blade_chembase" },
   { "pl_elexis", "elexis_base5"   },
   { "pl_jc",     "jc_base2"       },
   { "pl_blade",  "blade_base3"    },
   { "pl_elexis", "elexis_base2"   },
   { "pl_jc",     "jc_base6"       },
   { "pl_blade",  "blade_base5"    },
   { "pl_elexis", "elexis_base4"   },
   { "pl_jc",     "jc_base7"       },
   { "pl_blade",  "blade_base2"    },
   { "pl_elexis", "elexis_base6"   },
   { "pl_blade",  "blade_base4"    },
   { "pl_blade",  "blade_base6"    },
   { "pl_blade",  "blade_base"     }
};
static const int s_numBotLooks = ( int )( sizeof( s_botLooks ) / sizeof( s_botLooks[ 0 ] ) );
static int s_nextBotLook = 0;

//-----------------------------------------------------------------------------
// Runtime Waypoint Graph (Tier 2 navigation, no .bms files needed)
//-----------------------------------------------------------------------------
struct BotWaypoint
{
   Vector   origin;
   int      flags;
   int      numLinks;
   short    links[ BOT_MAX_WP_LINKS ];
   float    linkCost[ BOT_MAX_WP_LINKS ];
};

static BotWaypoint s_waypoints[ BOT_MAX_WAYPOINTS ];
static int         s_numWaypoints = 0;
static qboolean    s_waypointsSeeded = false;
static float       s_lastBreadcrumbTime = 0.0f;
static float       s_levelStartTime = 0.0f;
static float       s_nextAutoManageTime = 0.0f;
static qboolean    s_liftsReseeded = false;
static Vector      s_lastCombatPos( 0, 0, 0 );
static float       s_lastCombatTime = -100.0f;

#define BOT_MAX_SPATIAL_CELLS   1024
static int         s_numSpatialCells = 0;
static int         s_spatialCellBuiltWps = 0;
static short       s_cellStart[ BOT_MAX_SPATIAL_CELLS ];
static short       s_cellLen[ BOT_MAX_SPATIAL_CELLS ];
static short       s_cellWps[ BOT_MAX_WAYPOINTS ];
static short       s_wpToCell[ BOT_MAX_WAYPOINTS ];

//-----------------------------------------------------------------------------
// Per-Bot State (stored completely outside edict_t / gclient_t)
//-----------------------------------------------------------------------------
enum BotGoalType
{
   BOT_GOAL_NONE = 0,
   BOT_GOAL_ROAM,
   BOT_GOAL_ITEM,
   BOT_GOAL_ENEMY
};

enum BotPersonality
{
   BOT_PERS_AGGRESSIVE = 0,
   BOT_PERS_BALANCED,
   BOT_PERS_CAUTIOUS,
   BOT_PERS_CAMPER
};

enum BotChatKind
{
   BOT_CHAT_KILL = 0,
   BOT_CHAT_DEATH,
   BOT_CHAT_IDLE
};

struct BotState
{
   qboolean    active;
   int         slot;          // 0 .. maxclients-1
   edict_t     *edict;        // &g_edicts[slot + 1]
   char        name[ 32 ];
   float       skill;         // -1 = track b_skill cvar, else 0..10

   // View / Aiming
   Vector      viewAngles;    // current bot pitch/yaw/roll
   Vector      aimError;      // smoothly drifting skill-based aim error
   float       nextAimErrorTime;
   float       enemyFirstSeenTime;

   // Combat
   EntityPtr   enemy;
   Vector      lastEnemyPos;
   float       lastEnemySeenTime;
   float       lastHealth;
   float       nextWeaponCheckTime;
   int         strafeDir;     // -1, 0, +1
   float       nextStrafeSwitchTime;
   float       nextJumpTime;
   qboolean    respawnPulse;
   float       deathTime;

   // Goal & Navigation
   BotGoalType goalType;
   EntityPtr   goalEntity;
   Vector      goalPos;
   float       nextGoalEvalTime;
   float       nextPathPlanTime;

   // Tier 1: PathManager path
   Path        *nativePath;
   int         nativePathIdx;

   // Tier 2: Runtime waypoint A* path
   short       wpPath[ BOT_WP_MAX_PATH_LEN ];
   int         wpPathLen;
   int         wpPathIdx;

   // Stuck detection & recovery
   Vector      stuckCheckOrigin;
   float       stuckCheckTime;
   float       unstuckUntilTime;
   int         unstuckStrafeDir;
   float       doorUseCooldown;
   int         stuckStreak;       // consecutive stuck detections without getting free
   float       lastStuckTime;
   float       unstuckEscapeYaw;  // world yaw of the most open direction when stuck
   Vector      stuckAvoidPos;     // spot where the bot got wedged
   float       stuckAvoidUntil;
   Vector      stuckAnchorPos;    // where the current stuck streak started
   float       prevUnstuckYaw;    // previous escape yaw, to avoid retrying the same direction
   float       prevUnstuckYaw2;   // second-previous escape yaw, to prevent 2-direction ping-pong
   Vector      lingerOrigin;      // center of the area the bot has been moving around in
   float       lingerCheckTime;
   Vector      regionAnchorPos;   // macro region-lingering tracker
   float       regionAnchorTime;
   Vector      regionAvoidPos;    // stale region to leave behind
   float       regionAvoidUntil;
   Vector      waterLadderPos;    // committed ladder target when escaping deep water
   float       waterLadderUntil;
   qboolean    waterLadderLocked; // ignore item/roam until back on deck
   float       waterLadderTargetZ;
   float       waterLadderLastDist;
   float       waterLadderProgTime;
   qboolean    waterLadderStraight;
   int         waterExitType;     // 0=none, 1=ladder, 2=lift, 3=jumppad, 4=shore
   Vector      waterExitAvoid[ 4 ];
   float       waterExitAvoidUntil[ 4 ];
   int         waterExitAvoidNext;
   int         waterAvoidSide;
   float       waterAvoidUntil;
   Vector      highGoalAvoidPos;
   float       highGoalAvoidUntil;
   qboolean    wpPathPartial;
   qboolean    relocActive;       // active wing-escape relocation
   Vector      relocStartPos;
   float       relocStartTime;
   Vector      relocPrevDir;
   int         lastRoamWp;        // previous roam waypoint, so roaming keeps moving on
   int         wallFollowSide;
   float       wallFollowUntil;
   Vector      campPos;
   qboolean    campSet;
   float       campArrivedTime;
   float       campQuietSince;
   float       campLeaveUntil;

   // Personality & human-like imperfections (fun factor)
   int         personality;      // BotPersonality
   float       aimBiasYaw;       // per-bot tendency to pull aim slightly off
   float       aimBiasPitch;
   float       missUntilTime;    // deliberate "whiff" window
   float       nextMissRollTime;
   float       hesitateUntilTime;
   float       badWeaponUntilTime;
   float       nextBadWeaponRollTime;
   float       retreatUntilTime;
   float       nextRetreatRollTime;
   float       hurtReactUntilTime;
   int         hurtStrafeDir;
   float       nextCombatJumpTime;

   // Trash talk
   int         lastScore;
   qboolean    wasDead;
   int         pendingChat;      // -1 none, else BotChatKind
   float       pendingChatTime;
   float       nextChatTime;     // per-bot cooldown
   float       nextIdleChatRollTime;
   int         lastChatLine[ 3 ];
};

static BotState s_bots[ MAX_CLIENTS ];

//-----------------------------------------------------------------------------
// Math & Utility Helpers
//-----------------------------------------------------------------------------
static float Bot_Clamp( float v, float lo, float hi )
{
   if ( v < lo ) return lo;
   if ( v > hi ) return hi;
   return v;
}

static float Bot_Rand01( void )
{
   return ( float )( rand() & 0x7fff ) / 32767.0f;
}

static float Bot_CRand( void )
{
   return Bot_Rand01() * 2.0f - 1.0f;
}

static float Bot_AngleNormalize180( float a )
{
   while ( a > 180.0f )  a -= 360.0f;
   while ( a < -180.0f ) a += 360.0f;
   return a;
}

static float Bot_ApproachAngle( float current, float target, float maxStep )
{
   float diff = Bot_AngleNormalize180( target - current );
   if ( diff > maxStep )       diff = maxStep;
   else if ( diff < -maxStep ) diff = -maxStep;
   return Bot_AngleNormalize180( current + diff );
}

static Vector Bot_VecToAngles( const Vector &dir )
{
   Vector out( 0, 0, 0 );
   float horiz = sqrtf( dir.x * dir.x + dir.y * dir.y );
   if ( horiz < 0.0001f )
   {
      out.x = ( dir.z > 0.0f ) ? -90.0f : 90.0f;
      out.y = 0.0f;
   }
   else
   {
      out.y = ( float )( atan2( dir.y, dir.x ) * ( 180.0 / M_PI ) );
      out.x = ( float )( -atan2( dir.z, horiz ) * ( 180.0 / M_PI ) );
   }
   out.z = 0.0f;
   return out;
}

static float Bot_GetEffectiveSkill( const BotState *bot )
{
   float s = ( bot && bot->skill >= 0.0f ) ? bot->skill : ( b_skill ? b_skill->value : 2.0f );
   return Bot_Clamp( s, 0.0f, 10.0f );
}

static float skillFrac_early( const BotState *bot )
{
   return Bot_GetEffectiveSkill( bot ) / 10.0f;
}

static void Bot_ClearNativePath( BotState *bot )
{
   if ( bot->nativePath )
   {
      delete bot->nativePath;
      bot->nativePath = NULL;
   }
   bot->nativePathIdx = 1;
}

static void Bot_ClearAllPaths( BotState *bot )
{
   Bot_ClearNativePath( bot );
   bot->wpPathLen = 0;
   bot->wpPathIdx = 0;
}

static void Bot21_Reset( BotState *bot );

static void Bot_ResetState( BotState *bot )
{
   Bot21_Reset( bot );
   Bot_ClearNativePath( bot );
   bot->active = false;
   bot->slot = -1;
   bot->edict = NULL;
   bot->name[ 0 ] = '\0';
   bot->skill = -1.0f;
   bot->viewAngles = vec_zero;
   bot->aimError = vec_zero;
   bot->nextAimErrorTime = 0.0f;
   bot->enemyFirstSeenTime = 0.0f;
   bot->enemy = NULL;
   bot->lastEnemyPos = vec_zero;
   bot->lastEnemySeenTime = 0.0f;
   bot->lastHealth = 100.0f;
   bot->nextWeaponCheckTime = 0.0f;
   bot->strafeDir = 1;
   bot->nextStrafeSwitchTime = 0.0f;
   bot->nextJumpTime = 0.0f;
   bot->respawnPulse = false;
   bot->deathTime = 0.0f;
   bot->goalType = BOT_GOAL_NONE;
   bot->goalEntity = NULL;
   bot->goalPos = vec_zero;
   bot->nextGoalEvalTime = 0.0f;
   bot->nextPathPlanTime = 0.0f;
   bot->wpPathLen = 0;
   bot->wpPathIdx = 0;
   bot->stuckCheckOrigin = vec_zero;
   bot->stuckCheckTime = 0.0f;
   bot->unstuckUntilTime = 0.0f;
   bot->unstuckStrafeDir = 1;
   bot->doorUseCooldown = 0.0f;
   bot->stuckStreak = 0;
   bot->lastStuckTime = 0.0f;
   bot->unstuckEscapeYaw = 0.0f;
   bot->stuckAvoidPos = vec_zero;
   bot->stuckAvoidUntil = 0.0f;
   bot->stuckAnchorPos = vec_zero;
   bot->prevUnstuckYaw = 0.0f;
   bot->prevUnstuckYaw2 = 0.0f;
   bot->lingerOrigin = vec_zero;
   bot->lingerCheckTime = 0.0f;
   bot->regionAnchorPos = vec_zero;
   bot->regionAnchorTime = 0.0f;
   bot->regionAvoidPos = vec_zero;
   bot->regionAvoidUntil = 0.0f;
   bot->waterLadderPos = vec_zero;
   bot->waterLadderUntil = 0.0f;
   bot->waterLadderLocked = false;
   bot->waterLadderTargetZ = 0.0f;
   bot->waterLadderLastDist = 0.0f;
   bot->waterLadderProgTime = 0.0f;
   bot->waterLadderStraight = false;
   bot->waterExitType = 0;
   for ( int i = 0; i < 4; i++ )
   {
      bot->waterExitAvoid[ i ] = vec_zero;
      bot->waterExitAvoidUntil[ i ] = 0.0f;
   }
   bot->waterExitAvoidNext = 0;
   bot->waterAvoidSide = 1;
   bot->waterAvoidUntil = 0.0f;
   bot->highGoalAvoidPos = vec_zero;
   bot->highGoalAvoidUntil = 0.0f;
   bot->wpPathPartial = false;
   bot->relocActive = false;
   bot->relocStartPos = vec_zero;
   bot->relocStartTime = 0.0f;
   bot->relocPrevDir = vec_zero;
   bot->lastRoamWp = -1;
   bot->wallFollowSide = 1;
   bot->wallFollowUntil = 0.0f;
   bot->campPos = vec_zero;
   bot->campSet = false;
   bot->campArrivedTime = 0.0f;
   bot->campQuietSince = 0.0f;
   bot->campLeaveUntil = 0.0f;
   bot->personality = BOT_PERS_BALANCED;
   bot->aimBiasYaw = 0.0f;
   bot->aimBiasPitch = 0.0f;
   bot->missUntilTime = 0.0f;
   bot->nextMissRollTime = 0.0f;
   bot->hesitateUntilTime = 0.0f;
   bot->badWeaponUntilTime = 0.0f;
   bot->nextBadWeaponRollTime = 0.0f;
   bot->retreatUntilTime = 0.0f;
   bot->nextRetreatRollTime = 0.0f;
   bot->hurtReactUntilTime = 0.0f;
   bot->hurtStrafeDir = 1;
   bot->nextCombatJumpTime = 0.0f;
   bot->lastScore = 0;
   bot->wasDead = false;
   bot->pendingChat = -1;
   bot->pendingChatTime = 0.0f;
   bot->nextChatTime = 0.0f;
   bot->nextIdleChatRollTime = 0.0f;
   bot->lastChatLine[ 0 ] = bot->lastChatLine[ 1 ] = bot->lastChatLine[ 2 ] = -1;
}

//----------------------------------------------------------------------------- 
// Personalities: gives each bot a different feel so a match isn't five clones
//----------------------------------------------------------------------------- 
static const char *Bot_PersonalityName( int p )
{
   switch ( p )
   {
      case BOT_PERS_AGGRESSIVE: return "rusher";
      case BOT_PERS_CAUTIOUS:   return "cautious";
      case BOT_PERS_CAMPER:     return "camper";
      default:                  return "balanced";
   }
}

static void Bot_AssignPersonality( BotState *bot )
{
   // Give the spawned roster a visible mix: rusher, camper, cautious, balanced, rusher...
   static const int order[] = { BOT_PERS_AGGRESSIVE, BOT_PERS_CAMPER, BOT_PERS_CAUTIOUS, BOT_PERS_BALANCED, BOT_PERS_AGGRESSIVE, BOT_PERS_CAMPER };
   int n = 0;
   for ( int i = 0; i < MAX_CLIENTS; i++ )
   {
      if ( s_bots[ i ].active && &s_bots[ i ] != bot )
         n++;
   }
   bot->personality = order[ n % 6 ];

   // Small fixed aim bias per bot (some pull left, some right, some high/low)
   bot->aimBiasYaw   = Bot_CRand();
   bot->aimBiasPitch = Bot_CRand() * 0.5f;
}

//----------------------------------------------------------------------------- 
// 90s trash talk (original lines, playful)
//----------------------------------------------------------------------------- 
static const char *s_chatKill[] =
{
   // Early internet & 90s/00s gamer classics
   "pwned!",
   "owned. next!",
   "w00t! fragged",
   "all your base are belong to us",
   "you got served, n00b",
   "l33t skills, zero mercy",
   "rofl, did you even try?",
   "do a barrel roll... oh wait, too late",
   "you've got fragmail",
   "welcome to the danger zone",
   "game over, man. game over!",
   "get off my lawn and my server",
   "that was so 1337 it hurt",
   "pwned like it's 1999",
   "BOOM! headshot!",
   "it's over 9000!!",
   "gg no re",
   "alt+f4 for free armor",
   "check your ping, buddy",
   "mom picked up the phone, didn't she?",
   "360 no-scope... ok maybe 180",
   // 1996-2004 movies, games, TV, music & web
   "whoa. dodge this.",
   "there is no spoon... only rockets",
   "yeah, I'm gonna need you to respawn",
   "are you not entertained?!",
   "you shall not pass!",
   "60% of the time, it frags every time",
   "boy, that escalated quickly",
   "if you can dodge a wrench, you can dodge a rocket",
   "multipass to the respawn screen",
   "I'm doing my part!",
   "get out of my swamp!",
   "hail to the king, baby",
   "m-m-monster kill!",
   "humiliation!",
   "wort wort wort!",
   "deleted!",
   "you're the man now, dog!",
   "respect my authoritah!",
   "good news everyone, you're dead",
   "oops, I fragged you again",
   "bye bye bye!",
   "yeah baby, yeah!",
   "say my name... on the scoreboard"
};

static const char *s_chatDeath[] =
{
   // Early internet & 90s/00s gamer classics
   "lag! that was totally lag",
   "rofl, lucky shot",
   "I have no base left",
   "ok, you pwned me. this time.",
   "my 56k dropped, I swear",
   "cheap! report him to AOL",
   "brb, respawning",
   "leeroy jenkins!!! oh. I'm dead.",
   "you've got dead mail",
   "not l33t enough yet",
   "rematch! best of three!",
   "w00t... wait, that was me dying",
   "who unplugged my ball mouse?!",
   "dial-up aim strikes again",
   "hax! definitely hax!",
   "someone set us up the bomb",
   "my CRT flickered, I swear",
   "blue screen of death... literally",
   // 1996-2004 movies, games, TV, music & web
   "gosh! idiot!",
   "what is this, aim for ants?",
   "oh my god, you killed me!",
   "snake? snake?! SNAAAKE!",
   "wasted.",
   "ah shit, here we go again",
   "it's just one of those days",
   "looks like I've got a case of the Mondays",
   "curse your sudden but inevitable betrayal",
   "bite my shiny metal respawn",
   "enhance... nope, still dead",
   "sweet... wait, no, I'm dead"
};

static const char *s_chatIdle[] =
{
   // Early internet & 90s/00s gamer classics
   "w00t! who wants some?",
   "you've got mail... it's a challenge",
   "is this deathmatch or a walking tour?",
   "somebody fight me, n00bs",
   "anyone here l33t enough?",
   "rofl, where is everybody?",
   "pwnage incoming",
   "A/S/L? just kidding, just frag",
   "gl hf... mostly for me",
   "badger badger badger... where is everyone?",
   "campers gonna camp",
   "loading frag.exe...",
   "searching for targets on AltaVista...",
   "brb, grabbing a Surge",
   "whoa, quiet on the LAN tonight",
   // 1996-2004 movies, games, TV, music & web
   "come get some!",
   "first rule of deathmatch: don't miss",
   "stop trying to make camping happen",
   "my precious... rocket launcher",
   "you must construct additional pylons",
   "fire in the hole!",
   "who let the bots out?",
   "is mayonnaise a weapon?",
   "just a box? nope, probably a camper",
   "trogdor was a man... with a shotgun",
   "needs more cowbell... and more frags",
   "rise and shine, Mr. Respawn",
   "tonight... you."
};

static float s_lastGlobalChatTime = -100.0f;
#define BOT_RECENT_CHAT_MAX 36
static const char *s_recentChat[ BOT_RECENT_CHAT_MAX ];
static int s_recentChatPos = 0;
static int s_recentChatCount = 0;

static qboolean Bot_ChatRecentlyUsed( const char *line )
{
   for ( int i = 0; i < s_recentChatCount; i++ )
   {
      if ( s_recentChat[ i ] == line )
         return true;
   }
   return false;
}

static void Bot_ChatRecordUsed( const char *line )
{
   s_recentChat[ s_recentChatPos ] = line;
   s_recentChatPos = ( s_recentChatPos + 1 ) % BOT_RECENT_CHAT_MAX;
   if ( s_recentChatCount < BOT_RECENT_CHAT_MAX )
      s_recentChatCount++;
}

static int Bot_ChatLineCount( int kind )
{
   if ( kind == BOT_CHAT_KILL )  return ( int )( sizeof( s_chatKill ) / sizeof( s_chatKill[ 0 ] ) );
   if ( kind == BOT_CHAT_DEATH ) return ( int )( sizeof( s_chatDeath ) / sizeof( s_chatDeath[ 0 ] ) );
   return ( int )( sizeof( s_chatIdle ) / sizeof( s_chatIdle[ 0 ] ) );
}

static const char *Bot_ChatLine( int kind, int idx )
{
   if ( kind == BOT_CHAT_KILL )  return s_chatKill[ idx ];
   if ( kind == BOT_CHAT_DEATH ) return s_chatDeath[ idx ];
   return s_chatIdle[ idx ];
}

// Queue a line; it is spoken a moment later by Bot_ProcessChat.
static void Bot_QueueChat( BotState *bot, int kind, float chanceScale )
{
   if ( !b_chatter || !b_chatter->value )
      return;
   if ( bot->pendingChat >= 0 )
      return;
   if ( level.time < bot->nextChatTime )
      return;

   float chance = ( b_chatter_chance ? b_chatter_chance->value : 35.0f ) * chanceScale;
   if ( Bot_Rand01() * 100.0f >= chance )
      return;

   bot->pendingChat = kind;
   bot->pendingChatTime = level.time + 0.6f + Bot_Rand01() * 1.2f;
}

// Broadcast exactly like G_Say does for a normal public chat message:
// "name: text" to the dedicated console and to every human client.
static void Bot_Say( BotState *bot, const char *line )
{
   char text[ 256 ];
   const char *name = ( bot->edict && bot->edict->client ) ? bot->edict->client->pers.netname : bot->name;
   Com_sprintf( text, sizeof( text ), "%s: %s\n", name, line );

   if ( dedicated && dedicated->value )
      gi.cprintf( NULL, PRINT_CHAT, "%s", text );

   for ( int j = 1; j <= game.maxclients; j++ )
   {
      edict_t *other = &g_edicts[ j ];
      if ( !other->inuse || !other->client || Bot_IsBot( other ) )
         continue;
      gi.cprintf( other, PRINT_CHAT, "%s", text );
   }
}

static void Bot_ProcessChat( BotState *bot )
{
   if ( bot->pendingChat < 0 )
      return;
   if ( !b_chatter || !b_chatter->value )
   {
      bot->pendingChat = -1;
      return;
   }
   if ( level.time < bot->pendingChatTime )
      return;

   int kind = bot->pendingChat;
   bot->pendingChat = -1;

   // Global cooldown keeps several bots from talking over each other
   if ( level.time < s_lastGlobalChatTime + 5.0f || level.time < bot->nextChatTime )
      return;

   int n = Bot_ChatLineCount( kind );
   int avail[ 128 ];
   int numAvail = 0;
   for ( int i = 0; i < n && i < 128; i++ )
   {
      if ( i == bot->lastChatLine[ kind ] )
         continue;
      if ( !Bot_ChatRecentlyUsed( Bot_ChatLine( kind, i ) ) )
         avail[ numAvail++ ] = i;
   }
   int idx;
   if ( numAvail > 0 )
   {
      idx = avail[ rand() % numAvail ];
   }
   else
   {
      idx = rand() % n;
      if ( idx == bot->lastChatLine[ kind ] )
         idx = ( idx + 1 ) % n;
   }
   bot->lastChatLine[ kind ] = idx;

   const char *chosen = Bot_ChatLine( kind, idx );
   Bot_ChatRecordUsed( chosen );
   Bot_Say( bot, chosen );
   s_lastGlobalChatTime = level.time;
   bot->nextChatTime = level.time + 14.0f + Bot_Rand01() * 12.0f;
}

//-----------------------------------------------------------------------------
// Trace & Hazard Helpers
//-----------------------------------------------------------------------------
#define BOT_MAX_HURT_BOXES 64
typedef struct
{
   Vector mins;
   Vector maxs;
} BotHurtBox;

static BotHurtBox s_hurtBoxes[ BOT_MAX_HURT_BOXES ];
static int        s_numHurtBoxes = 0;

static void BotNav_CacheHurtTriggers( void )
{
   s_numHurtBoxes = 0;
   for ( edict_t *ed = active_edicts.next; ed != &active_edicts; ed = ed->next )
   {
      if ( !ed->inuse || !ed->entity )
         continue;
      const char *cls = ed->entity->getClassID();
      if ( !cls ) cls = ed->entity->getClassname();
      if ( !cls || Q_stricmp( cls, "trigger_hurt" ) )
         continue;
      if ( ed->absmax[ 0 ] <= ed->absmin[ 0 ] || ed->absmax[ 1 ] <= ed->absmin[ 1 ] )
         continue;
      if ( s_numHurtBoxes < BOT_MAX_HURT_BOXES )
      {
         s_hurtBoxes[ s_numHurtBoxes ].mins = Vector( ed->absmin[ 0 ] - 6.0f, ed->absmin[ 1 ] - 6.0f, ed->absmin[ 2 ] - 6.0f );
         s_hurtBoxes[ s_numHurtBoxes ].maxs = Vector( ed->absmax[ 0 ] + 6.0f, ed->absmax[ 1 ] + 6.0f, ed->absmax[ 2 ] + 16.0f );
         s_numHurtBoxes++;
      }
   }
}

static qboolean Bot_IsPointInHurtTrigger( const Vector &p )
{
   for ( int i = 0; i < s_numHurtBoxes; i++ )
   {
      if ( p.x >= s_hurtBoxes[ i ].mins.x && p.x <= s_hurtBoxes[ i ].maxs.x &&
           p.y >= s_hurtBoxes[ i ].mins.y && p.y <= s_hurtBoxes[ i ].maxs.y &&
           p.z >= s_hurtBoxes[ i ].mins.z && p.z <= s_hurtBoxes[ i ].maxs.z )
         return true;
   }
   return false;
}

static qboolean Bot_IsHazardAt( const Vector &pos )
{
   int contents = gi.pointcontents( const_cast<float *>( pos.vec3() ) );
   if ( contents & CONTENTS_LAVA )
      return true;
   if ( Bot_IsPointInHurtTrigger( pos ) )
      return true;
   return false;
}

// Trace downward up to maxDrop units looking for lava, mid-air/floor hurt triggers, or open voids.
static qboolean Bot_IsLavaBelow( const Vector &origin, float maxDrop, float *outDropDist )
{
   if ( Bot_IsHazardAt( origin + Vector( 0, 0, 4.0f ) ) )
   {
      if ( outDropDist ) *outDropDist = 0.0f;
      return true;
   }
   Vector start = origin + Vector( 0, 0, 16.0f );
   Vector end   = origin - Vector( 0, 0, maxDrop );
   trace_t tr = G_Trace( start, vec_zero, vec_zero, end, ( Entity * )NULL, MASK_SOLID | CONTENTS_LAVA, "Bot_LavaBelow" );
   if ( outDropDist )
      *outDropDist = ( tr.fraction >= 1.0f ) ? maxDrop : ( origin.z - tr.endpos[ 2 ] );
   if ( tr.contents & CONTENTS_LAVA )
      return true;
   float zBot = ( tr.fraction >= 1.0f ) ? ( origin.z - maxDrop ) : tr.endpos[ 2 ];
   // Check if the vertical drop segment intersects ANY trigger_hurt box (catches mid-air void/train triggers)
   for ( int i = 0; i < s_numHurtBoxes; i++ )
   {
      if ( origin.x >= s_hurtBoxes[ i ].mins.x && origin.x <= s_hurtBoxes[ i ].maxs.x &&
           origin.y >= s_hurtBoxes[ i ].mins.y && origin.y <= s_hurtBoxes[ i ].maxs.y &&
           s_hurtBoxes[ i ].maxs.z >= zBot && s_hurtBoxes[ i ].mins.z <= origin.z + 16.0f )
         return true;
   }
   // Nothing solid within a huge drop (open void on space/train maps)
   if ( tr.fraction >= 1.0f && maxDrop >= 512.0f )
      return true;
   if ( tr.fraction < 1.0f )
   {
      Vector hit( tr.endpos[ 0 ], tr.endpos[ 1 ], tr.endpos[ 2 ] );
      if ( Bot_IsHazardAt( hit - Vector( 0, 0, 4.0f ) ) || Bot_IsPointInHurtTrigger( hit + Vector( 0, 0, 12.0f ) ) )
         return true;
   }
   return false;
}

// Check if moving from fromPos along unit horizontal dir for checkDist is free of lava/hurt/voids
// (and free of drops deeper than maxSafeDrop when maxSafeDrop > 0).
static qboolean Bot_IsDirectionSafe( Entity *pl, const Vector &fromPos, const Vector &dir, float checkDist, float maxSafeDrop )
{
   Vector waist = fromPos + Vector( 0, 0, 22.0f );
   trace_t htr = G_Trace( waist, Vector( -10, -10, -6 ), Vector( 10, 10, 6 ), waist + dir * checkDist, pl, MASK_PLAYERSOLID, "Bot_DirSafeH" );
   float step = htr.fraction * checkDist;
   if ( step < 8.0f )
      return true; // wall right here; won't step into pit along this ray

   float dropDist = 0.0f;
   Vector probe = fromPos + dir * step;
   if ( Bot_IsPointInHurtTrigger( probe + Vector( 0, 0, 22.0f ) ) )
      return false;
   if ( Bot_IsLavaBelow( probe, 1024.0f, &dropDist ) )
      return false;
   if ( maxSafeDrop > 0.0f && dropDist > maxSafeDrop )
      return false;

   if ( step > 40.0f )
   {
      Vector midProbe = fromPos + dir * ( step * 0.5f );
      float midDrop = 0.0f;
      if ( Bot_IsPointInHurtTrigger( midProbe + Vector( 0, 0, 22.0f ) ) )
         return false;
      if ( Bot_IsLavaBelow( midProbe, 1024.0f, &midDrop ) )
         return false;
      if ( maxSafeDrop > 0.0f && midDrop > maxSafeDrop )
         return false;
   }
   return true;
}

static qboolean Bot_HasLineOfSight( Entity *viewer, const Vector &from, const Vector &to, Entity *target )
{
   trace_t tr = G_Trace( from, vec_zero, vec_zero, to, viewer, MASK_OPAQUE, "Bot_LOS" );
   if ( tr.fraction >= 1.0f )
      return true;
   if ( target && tr.ent == target->edict )
      return true;
   return false;
}

static qboolean Bot_IsWalkableLink( const Vector &a, const Vector &b )
{
   Vector diff = b - a;
   float dist = diff.length();
   if ( dist > BOT_WP_MAX_LINK_DIST || dist < 1.0f )
   return false;

   // Reject steep vertical climbs (can still drop down, handled asymmetrically if needed)
   // Steps and short ramps of up to 80 units are climbable; 56 rejected real steps.
   if ( diff.z > 80.0f )
   return false;
   if ( diff.z < -160.0f )
   return false;

   // Waist-height clearance trace
   Vector start = a + Vector( 0, 0, 28 );
   Vector end   = b + Vector( 0, 0, 28 );
   trace_t tr = G_Trace( start, Vector( -12, -12, -12 ), Vector( 12, 12, 12 ), end, ( Entity * )NULL, MASK_SOLID, "Bot_WPLink" );
   if ( tr.fraction < 1.0f )
   {
      // Allow links through doors
      qboolean door = ( tr.ent && tr.ent->entity && tr.ent->entity->isSubclassOf( Door ) );
      if ( !door )
      {
         // The full-width hull clips corners and railings on routes a player can walk.
         // Accept the link if a narrower hull gets through.
         trace_t narrow = G_Trace( start, Vector( -4, -4, -12 ), Vector( 4, 4, 12 ), end, ( Entity * )NULL, MASK_SOLID, "Bot_WPLinkNarrow" );
         if ( narrow.fraction < 1.0f )
         return false;
      }
   }

   // Multi-point floor & deep lava check to avoid linking over pits, hurt triggers, or lava
   static const float fracs[ 3 ] = { 0.25f, 0.50f, 0.75f };
   for ( int s = 0; s < 3; s++ )
   {
      Vector p = a + diff * fracs[ s ];
      float dropDist = 0.0f;
      if ( Bot_IsLavaBelow( p, 1024.0f, &dropDist ) )
         return false;
      if ( dropDist > 136.0f )
         return false;
   }

   return true;
}

//-----------------------------------------------------------------------------
// Tier 2 Runtime Waypoint Graph
//-----------------------------------------------------------------------------
static void BotNav_Reset( void )
{
   s_numWaypoints = 0;
   s_numHurtBoxes = 0;
   s_waypointsSeeded = false;
   s_lastBreadcrumbTime = 0.0f;
   s_numSpatialCells = 0;
   s_spatialCellBuiltWps = 0;
}

static int BotNav_FindNearest( const Vector &pos, float maxDist )
{
   int best = -1;
   float bestDistSq = maxDist * maxDist;
   for ( int i = 0; i < s_numWaypoints; i++ )
   {
      Vector d = s_waypoints[ i ].origin - pos;
      float dsq = d.x * d.x + d.y * d.y + d.z * d.z;
      if ( dsq < bestDistSq )
      {
         bestDistSq = dsq;
         best = i;
      }
   }
   return best;
}

static int BotNav_FindNearestReachable( const Vector &pos, float maxDist )
{
   int   order[ BOT_MAX_WAYPOINTS ];
   float dists[ BOT_MAX_WAYPOINTS ];
   int   n = 0;
   for ( int i = 0; i < s_numWaypoints; i++ )
   {
      float d = ( s_waypoints[ i ].origin - pos ).length();
      if ( d <= maxDist )
      {
         order[ n ] = i;
         dists[ n ] = d;
         n++;
      }
   }
   // insertion sort by distance
   for ( int i = 1; i < n; i++ )
   {
      int oi = order[ i ];
      float di = dists[ i ];
      int j = i - 1;
      while ( j >= 0 && dists[ j ] > di )
      {
         order[ j + 1 ] = order[ j ];
         dists[ j + 1 ] = dists[ j ];
         j--;
      }
      order[ j + 1 ] = oi;
      dists[ j + 1 ] = di;
   }
   int limit = ( n < 6 ) ? n : 6;
   for ( int i = 0; i < limit; i++ )
   {
      if ( dists[ i ] < 40.0f )
         return order[ i ];
      if ( Bot_IsWalkableLink( pos, s_waypoints[ order[ i ] ].origin ) )
         return order[ i ];
   }
   return ( n > 0 ) ? order[ 0 ] : -1;
}

static void BotNav_AddDirectedLink( int from, int to, float cost )
{
   if ( from < 0 || to < 0 || from == to || from >= s_numWaypoints || to >= s_numWaypoints )
      return;

   BotWaypoint &wp = s_waypoints[ from ];
   for ( int i = 0; i < wp.numLinks; i++ )
   {
      if ( wp.links[ i ] == to )
      {
         if ( cost < wp.linkCost[ i ] )
            wp.linkCost[ i ] = cost;
         return;
      }
   }

   if ( wp.numLinks < BOT_MAX_WP_LINKS )
   {
      wp.links[ wp.numLinks ] = ( short )to;
      wp.linkCost[ wp.numLinks ] = cost;
      wp.numLinks++;
      return;
   }

   // Link list full: protect vertical/teleporter/ladder/lift links from eviction,
   // and always allow a special link to evict the longest ordinary link.
   const int specialMask = ( BOT_WP_FLAG_TELEPORT | BOT_WP_FLAG_LADDER | BOT_WP_FLAG_LIFT | BOT_WP_FLAG_JUMPPAD );
   qboolean newSpecial = ( ( s_waypoints[ to ].flags & specialMask ) ||
                           ( wp.flags & BOT_WP_FLAG_TELEPORT ) ||
                           fabsf( s_waypoints[ to ].origin.z - wp.origin.z ) > 64.0f ) ? true : false;

   int worst = -1;
   for ( int i = 0; i < wp.numLinks; i++ )
   {
      int nb = wp.links[ i ];
      qboolean nbSpecial = ( nb >= 0 && nb < s_numWaypoints &&
                             ( ( s_waypoints[ nb ].flags & specialMask ) ||
                               fabsf( s_waypoints[ nb ].origin.z - wp.origin.z ) > 64.0f ) ) ? true : false;
      if ( nbSpecial )
         continue;
      if ( worst < 0 || wp.linkCost[ i ] > wp.linkCost[ worst ] )
         worst = i;
   }
   if ( worst >= 0 && ( newSpecial || cost < wp.linkCost[ worst ] ) )
   {
      wp.links[ worst ] = ( short )to;
      wp.linkCost[ worst ] = cost;
   }
}

static int BotNav_AddWaypoint( const Vector &pos, int flags, qboolean force )
{
   if ( s_numWaypoints >= BOT_MAX_WAYPOINTS )
      return -1;

   if ( Bot_IsHazardAt( pos ) )
      return -1;

   // Snap to floor if floating slightly
   Vector snapped = pos;
   trace_t tr = G_Trace( pos + Vector( 0, 0, 16 ), vec_zero, vec_zero, pos - Vector( 0, 0, 96 ), ( Entity * )NULL, MASK_SOLID, "Bot_WPSnap" );
   if ( tr.fraction < 1.0f && !tr.startsolid )
   {
      snapped = Vector( tr.endpos[ 0 ], tr.endpos[ 1 ], tr.endpos[ 2 ] + 4.0f );
   }

   if ( !force )
   {
      int existing = BotNav_FindNearest( snapped, BOT_WP_MIN_SPACING );
      if ( existing >= 0 )
      {
         s_waypoints[ existing ].flags |= flags;
         return existing;
      }
   }

   int idx = s_numWaypoints++;
   BotWaypoint &wp = s_waypoints[ idx ];
   wp.origin = snapped;
   wp.flags = flags;
   wp.numLinks = 0;

   // Connect to existing nearby waypoints
   for ( int i = 0; i < idx; i++ )
   {
      Vector d = s_waypoints[ i ].origin - snapped;
      float dist = d.length();
      if ( dist > BOT_WP_MAX_LINK_DIST )
         continue;

      if ( Bot_IsWalkableLink( snapped, s_waypoints[ i ].origin ) )
         BotNav_AddDirectedLink( idx, i, dist );
      if ( Bot_IsWalkableLink( s_waypoints[ i ].origin, snapped ) )
         BotNav_AddDirectedLink( i, idx, dist );
   }

   return idx;
}


//-----------------------------------------------------------------------------
// Flood-fill exploration. Walk outward from the seeded waypoints (spawns, items,
// teleporters) in player-sized steps, stepping up stairs and dropping off ledges,
// and drop connected nodes on the floor. Corridors and rooms with no item in them
// then get waypoints, and floors joined by stairs or drops get linked.
//-----------------------------------------------------------------------------
#define BOT_NAV_STEP      72.0f
#define BOT_NAV_STEPUP    20.0f
#define BOT_NAV_MAXDROP   260.0f

static Vector s_navMins( -16.0f, -16.0f, 0.0f );
static Vector s_navMaxs( 16.0f, 16.0f, 70.0f );

class BotTriggerPushAccessor : public TriggerPush
{
public:
   static Vector GetPushVelocity( const TriggerPush *tp ) { return static_cast<const BotTriggerPushAccessor *>( tp )->pushvelocity; }
   static int    GetRespondTo( const TriggerPush *tp )    { return static_cast<const BotTriggerPushAccessor *>( tp )->respondto; }
};

class BotTriggerPushAnyAccessor : public TriggerPushAny
{
public:
   static Vector GetPushVelocity( const TriggerPushAny *tp ) { return static_cast<const BotTriggerPushAnyAccessor *>( tp )->pushvelocity; }
   static int    GetRespondTo( const TriggerPushAny *tp )    { return static_cast<const BotTriggerPushAnyAccessor *>( tp )->respondto; }
};

// Return true only for trigger_push / trigger_pushany entities that actually push players upward
// (excludes NOT_PLAYERS triggers, horizontal wind jets, and downward currents/waterfalls).
static qboolean BotNav_IsUpwardJumpPad( Entity *ent, const Vector &center )
{
   if ( !ent )
      return false;
   const char *cls = ent->getClassname();
   if ( !cls )
      return false;

   Vector pvel = vec_zero;
   int respond = 0;
   if ( !Q_stricmp( cls, "trigger_push" ) && ent->isSubclassOf( TriggerPush ) )
   {
      TriggerPush *tp = ( TriggerPush * )ent;
      pvel = BotTriggerPushAccessor::GetPushVelocity( tp );
      respond = BotTriggerPushAccessor::GetRespondTo( tp );
   }
   else if ( !Q_stricmp( cls, "trigger_pushany" ) && ent->isSubclassOf( TriggerPushAny ) )
   {
      TriggerPushAny *tp = ( TriggerPushAny * )ent;
      pvel = BotTriggerPushAnyAccessor::GetPushVelocity( tp );
      respond = BotTriggerPushAnyAccessor::GetRespondTo( tp );
   }
   else
   {
      return false;
   }

   if ( !( respond & TRIGGER_PLAYERS ) )
      return false;

   const char *targ = ent->Target();
   if ( targ && targ[ 0 ] )
   {
      int tnum = G_FindTarget( 0, targ );
      Entity *tent = G_GetEntity( tnum );
      if ( tnum && tent )
         return ( tent->worldorigin.z > center.z + 32.0f ) ? true : false;
      return false;
   }

   float mag = pvel.length();
   if ( mag < 80.0f )
      return false;
   return ( pvel.z > 80.0f && pvel.z > 0.35f * mag ) ? true : false;
}

static qboolean BotNav_TraceIsDoor( const trace_t &tr )
{
   if ( !tr.ent || !tr.ent->entity )
      return false;
   if ( tr.ent->entity->isSubclassOf( Door ) )
      return true;
   const char *cls = tr.ent->entity->getClassname();
   if ( cls && !Q_stricmp( cls, "func_scriptobject" ) )
   {
      const char *tn = tr.ent->entity->TargetName();
      if ( tn && tn[ 0 ] )
      {
         char low[ 64 ];
         int i = 0;
         for ( ; tn[ i ] && i < 63; i++ )
            low[ i ] = ( tn[ i ] >= 'A' && tn[ i ] <= 'Z' ) ? ( char )( tn[ i ] + 32 ) : tn[ i ];
         low[ i ] = 0;
         if ( strstr( low, "door" ) || strstr( low, "gate" ) || strstr( low, "hatch" ) || strstr( low, "bar" ) )
            return true;
      }
   }
   return false;
}

static qboolean BotNav_PassDoor( const trace_t &tr, const Vector &dir, Vector &reached )
{
   Vector hit( tr.endpos[ 0 ], tr.endpos[ 1 ], tr.endpos[ 2 ] );
   for ( float extra = 8.0f; extra <= 160.0f; extra += 8.0f )
   {
      Vector p = hit + dir * extra;
      trace_t solid = G_Trace( p, s_navMins, s_navMaxs, p, ( Entity * )NULL, MASK_PLAYERSOLID, "Bot_NavDoor" );
      if ( solid.startsolid || solid.allsolid )
         continue;
      reached = p;
      return true;
   }
   return false;
}

// Move a player hull from 'from' (feet position) along dir for dist, stepping up
// stairs. On success 'reached' is where the hull ended, still at move height.
static qboolean BotNav_MoveHoriz( const Vector &from, const Vector &dir, float dist, Vector &reached )
{
   Vector start = from + Vector( 0, 0, 1.0f );
   Vector end = start + dir * dist;
   trace_t tr = G_Trace( start, s_navMins, s_navMaxs, end, ( Entity * )NULL, MASK_PLAYERSOLID, "Bot_NavProbe" );
   if ( tr.startsolid || tr.allsolid )
      return false;
   if ( tr.fraction >= 1.0f )
   {
      reached = Vector( tr.endpos[ 0 ], tr.endpos[ 1 ], tr.endpos[ 2 ] );
      return true;
   }
   if ( BotNav_TraceIsDoor( tr ) )
      return BotNav_PassDoor( tr, dir, reached );

   // Blocked: step up, like a player walking up stairs or a ramp.
   Vector up = start + Vector( 0, 0, BOT_NAV_STEPUP );
   trace_t upTr = G_Trace( start, s_navMins, s_navMaxs, up, ( Entity * )NULL, MASK_PLAYERSOLID, "Bot_NavStepUp" );
   if ( upTr.startsolid || upTr.allsolid || upTr.fraction < 1.0f )
      return false;
   Vector upEnd = up + dir * dist;
   trace_t fwd = G_Trace( up, s_navMins, s_navMaxs, upEnd, ( Entity * )NULL, MASK_PLAYERSOLID, "Bot_NavStepFwd" );
   if ( fwd.startsolid || fwd.allsolid )
      return false;
   if ( fwd.fraction < 0.2f )
   {
      if ( BotNav_TraceIsDoor( fwd ) )
         return BotNav_PassDoor( fwd, dir, reached );
      return false;
   }
   reached = Vector( fwd.endpos[ 0 ], fwd.endpos[ 1 ], fwd.endpos[ 2 ] );
   return true;
}

static qboolean BotNav_DropToFloor( const Vector &pos, Vector &land )
{
   Vector down = pos - Vector( 0, 0, BOT_NAV_MAXDROP + 40.0f );
   trace_t fl = G_Trace( pos, s_navMins, s_navMaxs, down, ( Entity * )NULL, MASK_PLAYERSOLID, "Bot_NavDrop" );
   if ( fl.startsolid || fl.allsolid || fl.fraction >= 1.0f )
      return false;
   land = Vector( fl.endpos[ 0 ], fl.endpos[ 1 ], fl.endpos[ 2 ] );
   return true;
}

static qboolean BotNav_BadContents( const Vector &land )
{
   if ( Bot_IsHazardAt( land + Vector( 0, 0, 8.0f ) ) )
      return true;
   if ( Bot_IsHazardAt( land - Vector( 0, 0, 8.0f ) ) )
      return true;
   if ( Bot_IsLavaBelow( land, 48.0f, NULL ) )
      return true;
   return false;
}

static qboolean BotNav_ProbeStep( const Vector &from, const Vector &dir, float dist, Vector &out )
{
   // Advance in short pieces so a staircase, which rises more than one step over
   // the whole distance, can still be climbed one step at a time.
   Vector cur = from;
   float left = dist;
   int guard = 0;
   while ( left > 1.0f && guard++ < 12 )
   {
      float piece = ( left < 20.0f ) ? left : 20.0f;
      Vector reached;
      if ( !BotNav_MoveHoriz( cur, dir, piece, reached ) )
         return false;
      Vector land;
      if ( !BotNav_DropToFloor( reached, land ) )
         return false;
      float dz = land.z - cur.z;
      if ( dz > BOT_NAV_STEPUP + 6.0f )
         return false;
      if ( BotNav_BadContents( land ) )
         return false;
      cur = land;
      left -= piece;
   }
   if ( cur.z - from.z < -BOT_NAV_MAXDROP )
      return false;
   out = cur;
   return true;
}

static int BotNav_FindNearHorizontal( const Vector &pos, float horiz, float vert )
{
   int best = -1;
   float bestD = horiz;
   for ( int i = 0; i < s_numWaypoints; i++ )
   {
      Vector d = s_waypoints[ i ].origin - pos;
      if ( fabsf( d.z ) > vert )
         continue;
      float h = sqrtf( d.x * d.x + d.y * d.y );
      if ( h < bestD )
      {
         bestD = h;
         best = i;
      }
   }
   return best;
}

// Can a player get from a to b along the straight line by walking, stepping up
// or dropping, checked in short pieces.
static qboolean BotNav_CanTraverse( const Vector &a, const Vector &b )
{
   Vector d = b - a;
   float horiz = sqrtf( d.x * d.x + d.y * d.y );
   if ( horiz < 1.0f )
      return ( fabsf( d.z ) < 32.0f ) ? true : false;
   Vector dir( d.x / horiz, d.y / horiz, 0.0f );
   Vector cur = a;
   float left = horiz;
   int guard = 0;
   while ( left > 1.0f && guard++ < 16 )
   {
      float step = ( left < BOT_NAV_STEP ) ? left : BOT_NAV_STEP;
      Vector next;
      if ( !BotNav_ProbeStep( cur, dir, step, next ) )
         return false;
      cur = next;
      left -= step;
   }
   Vector diff = cur - b;
   float h = sqrtf( diff.x * diff.x + diff.y * diff.y );
   return ( h < 40.0f && fabsf( diff.z ) < 32.0f ) ? true : false;
}

static void BotNav_ConnectStep( int cur, int to )
{
   float dist = ( s_waypoints[ to ].origin - s_waypoints[ cur ].origin ).length();
   if ( BotNav_CanTraverse( s_waypoints[ cur ].origin, s_waypoints[ to ].origin ) )
      BotNav_AddDirectedLink( cur, to, dist );
   if ( BotNav_CanTraverse( s_waypoints[ to ].origin, s_waypoints[ cur ].origin ) )
      BotNav_AddDirectedLink( to, cur, dist );
}

static qboolean BotNav_IsLadderPoint( const Vector &p )
{
   int c = gi.pointcontents( const_cast<float *>( p.vec3() ) );
   return ( c & CONTENTS_LADDER ) ? true : false;
}

static qboolean BotNav_IsWaterPoint( const Vector &p )
{
   int c = gi.pointcontents( const_cast<float *>( p.vec3() ) );
   return ( c & CONTENTS_WATER ) ? true : false;
}

// Probe for a CONTENTS_LADDER in direction dir from 'from' (climbing UP).
// Returns newly added top waypoint index (or -1) so BFS can explore the upper floor.
static int BotNav_ProbeLadderUp( int cur, const Vector &from, const Vector &dir )
{
   qboolean found = false;
   Vector ladPos = from;

   // Zero-width ray at two heights so we hit exact 4u-thick ladder brushes (never stopped short by a 14u hull)
   static const float zTries[ 2 ] = { 28.0f, 56.0f };
   for ( int zi = 0; zi < 2 && !found; zi++ )
   {
      Vector start = from + Vector( 0, 0, zTries[ zi ] );
      Vector end = start + dir * ( BOT_NAV_STEP + 36.0f );
      trace_t tr = G_Trace( start, vec_zero, vec_zero, end, ( Entity * )NULL, MASK_SOLID | CONTENTS_LADDER, "Bot_NavLadRay" );
      if ( tr.fraction < 1.0f )
      {
         Vector hit( tr.endpos[ 0 ], tr.endpos[ 1 ], tr.endpos[ 2 ] );
         if ( tr.contents & CONTENTS_LADDER )
         {
            // Step 2u inside the ladder brush so pointcontents stays inside the 4u brush
            ladPos = hit + dir * 2.0f;
            found = true;
         }
         else
         {
            for ( float extra = 2.0f; extra <= 10.0f; extra += 2.0f )
            {
               Vector p = hit + dir * extra;
               if ( BotNav_IsLadderPoint( p ) )
               {
                  ladPos = p;
                  found = true;
                  break;
               }
            }
         }
      }
   }
   if ( !found )
      return -1;

   // Make sure a player hull can reach the base of the ladder from 'from'
   Vector baseCheck = ladPos - dir * 18.0f;
   trace_t reachTr = G_Trace( from + Vector( 0, 0, 28.0f ), Vector( -12, -12, -10 ), Vector( 12, 12, 10 ),
                              Vector( baseCheck.x, baseCheck.y, from.z + 28.0f ), ( Entity * )NULL, MASK_SOLID, "Bot_NavLadReach" );
   if ( reachTr.fraction < 0.92f )
      return -1;

   // Walk up the ladder in 16u increments to find its top
   float topZ = ladPos.z;
   int missStreak = 0;
   for ( float z = ladPos.z + 16.0f; z <= ladPos.z + 680.0f; z += 16.0f )
   {
      Vector p0( ladPos.x, ladPos.y, z );
      Vector p1 = p0 + dir * 4.0f;
      Vector p2 = p0 - dir * 4.0f;
      if ( BotNav_IsLadderPoint( p0 ) || BotNav_IsLadderPoint( p1 ) || BotNav_IsLadderPoint( p2 ) )
      {
         topZ = z;
         missStreak = 0;
      }
      else
      {
         missStreak++;
         if ( missStreak >= 2 )
            break;
      }
   }

   if ( topZ - from.z < 48.0f )
      return -1;

   // Find a walkable landing at or just above topZ (check forward, sides, and behind ladder)
   Vector right( -dir.y, dir.x, 0.0f );
   Vector back = dir * -1.0f;
   Vector dirsTry[ 8 ] = { dir, dir + right * 0.6f, dir - right * 0.6f, right, right * -1.0f, back, back + right * 0.6f, back - right * 0.6f };
   Vector topLand = vec_zero;
   qboolean gotTop = false;
   for ( float zOff = 16.0f; zOff <= 76.0f && !gotTop; zOff += 20.0f )
   {
      for ( int di = 0; di < 8 && !gotTop; di++ )
      {
         Vector td = dirsTry[ di ];
         td.normalize();
         for ( float dist = 28.0f; dist <= 88.0f; dist += 20.0f )
         {
            Vector probe( ladPos.x + td.x * dist, ladPos.y + td.y * dist, topZ + zOff );
            trace_t solid = G_Trace( probe, s_navMins, s_navMaxs, probe, ( Entity * )NULL, MASK_PLAYERSOLID, "Bot_NavLadTop" );
            if ( solid.startsolid || solid.allsolid )
               continue;
            Vector land;
            if ( !BotNav_DropToFloor( probe, land ) )
               continue;
            if ( land.z < from.z + 44.0f || land.z > topZ + 64.0f )
               continue;
            if ( BotNav_BadContents( land ) )
               continue;
            topLand = land;
            gotTop = true;
            break;
         }
      }
   }
   if ( !gotTop )
      return -1;

   // Base waypoint right in front of the ladder
   s_waypoints[ cur ].flags |= BOT_WP_FLAG_LADDER;
   int topWp = BotNav_FindNearHorizontal( topLand, 56.0f, 36.0f );
   int newAdded = -1;
   if ( topWp < 0 )
   {
      topWp = BotNav_AddWaypoint( topLand, BOT_WP_FLAG_LADDER, true );
      if ( topWp >= 0 )
         newAdded = topWp;
   }
   else
   {
      s_waypoints[ topWp ].flags |= BOT_WP_FLAG_LADDER;
   }

   if ( topWp >= 0 && topWp != cur )
   {
      float cost = ( topLand - from ).length() * 1.15f;
      BotNav_AddDirectedLink( cur, topWp, cost );
      if ( topLand.z - from.z <= 360.0f )
         BotNav_AddDirectedLink( topWp, cur, cost * 1.1f );
   }
   return newAdded;
}

// Probe downward from a ledge edge for a ladder descending into a lower deck or water.
// Uses zero-width rays back toward the ledge face so 4u-thick ladder brushes are reliably hit.
static void BotNav_ProbeLadderDown( int cur, const Vector &from, const Vector &dir )
{
   Vector ahead = from + dir * 48.0f;
   trace_t clear = G_Trace( from + Vector( 0, 0, 24.0f ), Vector( -12, -12, -10 ), Vector( 12, 12, 10 ), ahead + Vector( 0, 0, 24.0f ), ( Entity * )NULL, MASK_PLAYERSOLID, "Bot_NavLadDnClr" );
   if ( clear.fraction < 0.7f )
      return;

   // Cast horizontal zero-width rays back toward the wall below the ledge to hit a 4u ladder brush
   qboolean found = false;
   Vector ladPos = ahead;
   static const float dnZ[ 3 ] = { 48.0f, 112.0f, 200.0f };
   for ( int zi = 0; zi < 3 && !found; zi++ )
   {
      Vector rStart( ahead.x, ahead.y, from.z - dnZ[ zi ] );
      Vector rEnd( from.x - dir.x * 16.0f, from.y - dir.y * 16.0f, from.z - dnZ[ zi ] );
      trace_t tr = G_Trace( rStart, vec_zero, vec_zero, rEnd, ( Entity * )NULL, MASK_SOLID | CONTENTS_LADDER, "Bot_NavLadDnRay" );
      if ( tr.fraction < 1.0f && ( tr.contents & CONTENTS_LADDER ) )
      {
         ladPos = Vector( tr.endpos[ 0 ], tr.endpos[ 1 ], tr.endpos[ 2 ] ) - dir * 2.0f;
         found = true;
      }
   }
   if ( !found )
      return;

   // Follow the ladder downward to find its bottom (floor or water surface)
   float botZ = ladPos.z;
   int missStreak = 0;
   for ( float z = ladPos.z - 16.0f; z >= from.z - 460.0f; z -= 16.0f )
   {
      Vector p0( ladPos.x, ladPos.y, z );
      Vector p1 = p0 + dir * 4.0f;
      Vector p2 = p0 - dir * 4.0f;
      if ( BotNav_IsLadderPoint( p0 ) || BotNav_IsLadderPoint( p1 ) || BotNav_IsLadderPoint( p2 ) )
      {
         botZ = z;
         missStreak = 0;
      }
      else
      {
         missStreak++;
         if ( missStreak >= 2 )
            break;
      }
   }
   if ( from.z - botZ < 64.0f )
      return;

   // Place bottom waypoint just in front of the ladder face (at water surface or floor)
   Vector probe( ladPos.x + dir.x * 22.0f, ladPos.y + dir.y * 22.0f, botZ + 12.0f );
   Vector land = probe;
   qboolean inWater = BotNav_IsWaterPoint( probe ) || BotNav_IsWaterPoint( probe - Vector( 0, 0, 24.0f ) );
   qboolean ok = false;
   if ( inWater )
   {
      land = probe;
      ok = true;
   }
   else
   {
      ok = BotNav_DropToFloor( probe, land );
   }
   if ( !ok || BotNav_BadContents( land ) )
      return;

   int botWp = BotNav_FindNearHorizontal( land, 56.0f, 44.0f );
   if ( botWp < 0 )
      botWp = BotNav_AddWaypoint( land, BOT_WP_FLAG_LADDER, true );
   else
      s_waypoints[ botWp ].flags |= BOT_WP_FLAG_LADDER;

   if ( botWp >= 0 && botWp != cur )
   {
      s_waypoints[ cur ].flags |= BOT_WP_FLAG_LADDER;
      float cost = ( from - land ).length() * 1.15f;
      BotNav_AddDirectedLink( botWp, cur, cost );
      if ( from.z - land.z <= 380.0f )
         BotNav_AddDirectedLink( cur, botWp, cost * 1.1f );
   }
}

static void BotNav_FloodFill( void )
{
   static short queue[ BOT_MAX_WAYPOINTS ];
   int qh = 0, qt = 0;
   int seeds = s_numWaypoints;
   for ( int i = 0; i < s_numWaypoints; i++ )
      queue[ qt++ ] = ( short )i;

   static const float dirs[ 16 ][ 2 ] =
   {
      { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 },
      { 0.7071f, 0.7071f }, { 0.7071f, -0.7071f }, { -0.7071f, 0.7071f }, { -0.7071f, -0.7071f },
      { 0.9239f, 0.3827f }, { 0.9239f, -0.3827f }, { -0.9239f, 0.3827f }, { -0.9239f, -0.3827f },
      { 0.3827f, 0.9239f }, { 0.3827f, -0.9239f }, { -0.3827f, 0.9239f }, { -0.3827f, -0.9239f }
   };

   while ( qh < qt && s_numWaypoints < BOT_MAX_WAYPOINTS - 1 )
   {
      int cur = queue[ qh++ ];
      // Seeds also look along 8 in-between directions to slip into narrow openings.
      int ndirs = ( cur < seeds ) ? 16 : 8;
      for ( int d = 0; d < ndirs; d++ )
      {
         if ( s_numWaypoints >= BOT_MAX_WAYPOINTS - 1 )
            break;
         Vector from = s_waypoints[ cur ].origin;
         Vector dir( dirs[ d ][ 0 ], dirs[ d ][ 1 ], 0.0f );
         Vector land;
         if ( !BotNav_ProbeStep( from, dir, BOT_NAV_STEP, land ) )
         {
            // Blocked or deep drop: check for an upward or downward ladder here
            int topAdded = BotNav_ProbeLadderUp( cur, from, dir );
            if ( topAdded >= 0 && qt < BOT_MAX_WAYPOINTS )
               queue[ qt++ ] = ( short )topAdded;
            BotNav_ProbeLadderDown( cur, from, dir );
            continue;
         }
         // Even when horizontal step succeeded, a ladder may be adjacent on a wall
         if ( d < 8 )
         {
            int topAdded = BotNav_ProbeLadderUp( cur, from, dir );
            if ( topAdded >= 0 && qt < BOT_MAX_WAYPOINTS )
               queue[ qt++ ] = ( short )topAdded;
         }

         int near = BotNav_FindNearHorizontal( land, 52.0f, 28.0f );
         if ( near == cur )
            continue;
         if ( near >= 0 )
         {
            BotNav_ConnectStep( cur, near );
            continue;
         }

         int added = BotNav_AddWaypoint( land, 0, true );
         if ( added < 0 || added == cur )
            continue;
         BotNav_ConnectStep( cur, added );
         if ( qt < BOT_MAX_WAYPOINTS )
            queue[ qt++ ] = ( short )added;
      }
   }

   // Seeded waypoints (items) can sit a little off the explored grid. Join any
   // node that still has no way in or out to nearby explored nodes.
   int n = s_numWaypoints;
   for ( int i = 0; i < n; i++ )
   {
      int incoming = 0;
      for ( int j = 0; j < n && incoming == 0; j++ )
         for ( int k = 0; k < s_waypoints[ j ].numLinks; k++ )
            if ( s_waypoints[ j ].links[ k ] == i ) { incoming++; break; }
      qboolean isSpecial = ( s_waypoints[ i ].flags & ( BOT_WP_FLAG_TELEPORT | BOT_WP_FLAG_LIFT ) ) ? true : false;
      if ( !isSpecial && s_waypoints[ i ].numLinks > 0 && incoming > 0 )
         continue;
      float maxD = isSpecial ? 220.0f : 200.0f;
      for ( int j = 0; j < n; j++ )
      {
         if ( i == j )
            continue;
         Vector dd = s_waypoints[ j ].origin - s_waypoints[ i ].origin;
         float dist = dd.length();
         if ( dist > maxD )
            continue;
         if ( BotNav_CanTraverse( s_waypoints[ i ].origin, s_waypoints[ j ].origin ) )
            BotNav_AddDirectedLink( i, j, dist );
         if ( BotNav_CanTraverse( s_waypoints[ j ].origin, s_waypoints[ i ].origin ) )
            BotNav_AddDirectedLink( j, i, dist );
         // Teleporter & lift brush triggers can stop CanTraverse slightly short; allow LOS link when close & same floor
         if ( isSpecial && fabsf( dd.z ) < 64.0f )
         {
            Vector a = s_waypoints[ i ].origin + Vector( 0, 0, 24.0f );
            Vector b = s_waypoints[ j ].origin + Vector( 0, 0, 24.0f );
            trace_t tr = G_Trace( a, vec_zero, vec_zero, b, ( Entity * )NULL, MASK_SOLID, "Bot_NavSpecLink" );
            if ( tr.fraction >= 0.95f )
            {
               BotNav_AddDirectedLink( j, i, dist );
               BotNav_AddDirectedLink( i, j, dist );
            }
         }
      }
   }
}

static qboolean BotNav_NameLooksLikeLift( const char *s )
{
   if ( !s || !s[ 0 ] ) return false;
   char low[ 64 ];
   int i = 0;
   for ( ; s[ i ] && i < 63; i++ )
      low[ i ] = ( s[ i ] >= 'A' && s[ i ] <= 'Z' ) ? ( char )( s[ i ] + 32 ) : s[ i ];
   low[ i ] = '\0';
   return ( strstr( low, "lift" ) || strstr( low, "plat" ) || strstr( low, "vator" ) || strstr( low, "elev" ) ) ? true : false;
}

static void BotNav_SeedLifts( void )
{
   for ( edict_t *ed = active_edicts.next; ed != &active_edicts; ed = ed->next )
   {
      if ( !ed->inuse || !ed->entity || ed->solid == SOLID_NOT )
         continue;
      Entity *ent = ed->entity;
      const char *cls = ent->getClassID();
      if ( !cls )
         cls = ent->getClassname();
      if ( !cls )
         continue;
      qboolean isPlat = ( !Q_stricmp( cls, "func_plat" ) ) ? true : false;
      qboolean isScriptLift = ( !Q_stricmp( cls, "func_scriptobject" ) && BotNav_NameLooksLikeLift( ent->TargetName() ) ) ? true : false;
      if ( !isPlat && !isScriptLift )
         continue;

      float sx = ed->absmax[ 0 ] - ed->absmin[ 0 ];
      float sy = ed->absmax[ 1 ] - ed->absmin[ 1 ];
      float sz = ed->absmax[ 2 ] - ed->absmin[ 2 ];
      if ( sx < 40.0f || sy < 40.0f || sz > 512.0f )
         continue;

      Vector topCenter( 0.5f * ( ed->absmin[ 0 ] + ed->absmax[ 0 ] ),
                        0.5f * ( ed->absmin[ 1 ] + ed->absmax[ 1 ] ),
                        ed->absmax[ 2 ] + 4.0f );

      int liftWp = BotNav_FindNearHorizontal( topCenter, 48.0f, 36.0f );
      if ( liftWp < 0 )
         liftWp = BotNav_AddWaypoint( topCenter, BOT_WP_FLAG_LIFT, true );
      else
         s_waypoints[ liftWp ].flags |= BOT_WP_FLAG_LIFT;
      if ( liftWp < 0 )
         continue;

      // Connect nearby floor waypoints onto the lift
      int baseLinks = 0, topLinks = 0;
      for ( int j = 0; j < s_numWaypoints; j++ )
      {
         if ( j == liftWp ) continue;
         Vector dd = s_waypoints[ j ].origin - s_waypoints[ liftWp ].origin;
         float horiz = sqrtf( dd.x * dd.x + dd.y * dd.y );
         if ( horiz < 300.0f && fabsf( dd.z ) < 72.0f )
         {
            Vector a = s_waypoints[ j ].origin + Vector( 0, 0, 28.0f );
            Vector b = s_waypoints[ liftWp ].origin + Vector( 0, 0, 28.0f );
            trace_t tr = G_Trace( a, vec_zero, vec_zero, b, ( Entity * )NULL, MASK_SOLID, "Bot_NavLiftBase" );
            if ( tr.fraction >= 0.85f || horiz < 120.0f )
            {
               BotNav_AddDirectedLink( j, liftWp, horiz );
               BotNav_AddDirectedLink( liftWp, j, horiz );
               baseLinks++;
            }
         }
      }

      // Link to any previously seeded LIFT waypoint vertically aligned (both up and down)
      for ( int j = 0; j < s_numWaypoints; j++ )
      {
         if ( j == liftWp ) continue;
         if ( !( s_waypoints[ j ].flags & BOT_WP_FLAG_LIFT ) ) continue;
         Vector dd = s_waypoints[ j ].origin - s_waypoints[ liftWp ].origin;
         float horiz = sqrtf( dd.x * dd.x + dd.y * dd.y );
         float adz = fabsf( dd.z );
         if ( horiz < 72.0f && adz >= 80.0f && adz <= 460.0f )
         {
            BotNav_AddDirectedLink( liftWp, j, adz * 1.15f );
            BotNav_AddDirectedLink( j, liftWp, adz * 1.15f );
            topLinks++;
         }
      }

      // Connect lift to existing floor waypoints on all distinct Z bands served by the shaft (both above and below)
      for ( int band = -6; band <= 5; band++ )
      {
         if ( band == 0 ) continue;
         float bandZ = topCenter.z + ( float )band * 112.0f;
         int bestWp = -1;
         float bestH = 340.0f;
         for ( int j = 0; j < s_numWaypoints; j++ )
         {
            if ( j == liftWp ) continue;
            Vector dd = s_waypoints[ j ].origin - topCenter;
            if ( fabsf( s_waypoints[ j ].origin.z - bandZ ) > 56.0f )
               continue;
            if ( fabsf( dd.z ) < 80.0f )
               continue;
            float h = sqrtf( dd.x * dd.x + dd.y * dd.y );
            if ( h < bestH && s_waypoints[ j ].numLinks > 0 )
            {
               bestH = h;
               bestWp = j;
            }
         }
         if ( bestWp >= 0 )
         {
            float dist = ( s_waypoints[ bestWp ].origin - topCenter ).length();
            BotNav_AddDirectedLink( liftWp, bestWp, dist * 1.15f );
            BotNav_AddDirectedLink( bestWp, liftWp, dist * 1.15f );
            topLinks++;
         }
      }

      // Probe upper landings reachable when the lift rises (120..360u above, 8 directions)
      static const float cdirs[ 8 ][ 2 ] = {
         {1,0}, {-1,0}, {0,1}, {0,-1},
         {0.7071f,0.7071f}, {0.7071f,-0.7071f}, {-0.7071f,0.7071f}, {-0.7071f,-0.7071f}
      };
      float halfSpan = ( sx > sy ? sx : sy ) * 0.5f;
      for ( float rise = 120.0f; rise <= 360.0f; rise += 40.0f )
      {
         for ( int d = 0; d < 8; d++ )
         {
            for ( float extra = 36.0f; extra <= 120.0f; extra += 28.0f )
            {
               float outDist = halfSpan + extra;
               Vector probe( topCenter.x + cdirs[ d ][ 0 ] * outDist,
                             topCenter.y + cdirs[ d ][ 1 ] * outDist,
                             topCenter.z + rise + 24.0f );
               trace_t solid = G_Trace( probe, s_navMins, s_navMaxs, probe, ( Entity * )NULL, MASK_PLAYERSOLID, "Bot_NavLiftTop" );
               if ( solid.startsolid || solid.allsolid )
                  continue;
               Vector land;
               if ( !BotNav_DropToFloor( probe, land ) )
                  continue;
               if ( land.z < topCenter.z + 80.0f || land.z > topCenter.z + rise + 64.0f )
                  continue;
               int upWp = BotNav_FindNearHorizontal( land, 140.0f, 64.0f );
               if ( upWp >= 0 && upWp != liftWp )
               {
                  BotNav_AddDirectedLink( liftWp, upWp, ( land - topCenter ).length() * 1.15f );
                  topLinks++;
                  break;
               }
            }
         }
      }
      if ( b_debug && b_debug->value )
         gi.dprintf( "RadBots: lift '%s' wp %d at (%.0f %.0f %.0f) baseLinks=%d topLinks=%d\n",
                     ent->TargetName() ? ent->TargetName() : cls, liftWp, topCenter.x, topCenter.y, topCenter.z, baseLinks, topLinks );
   }
}

static void BotNav_SeedFromMap( void )
{
   if ( s_waypointsSeeded )
      return;
   s_waypointsSeeded = true;
   BotNav_CacheHurtTriggers();

   // Seed waypoints from spawn points, pickup items, and teleporters
   for ( edict_t *ed = active_edicts.next; ed != &active_edicts; ed = ed->next )
   {
      if ( !ed->inuse || !ed->entity )
         continue;

      Entity *ent = ed->entity;
      const char *cls = ent->getClassID();
      if ( !cls )
         cls = ent->getClassname();
      if ( !cls )
         continue;

      if ( !Q_stricmp( cls, "info_player_deathmatch" ) || !Q_stricmp( cls, "info_player_start" ) )
      {
         BotNav_AddWaypoint( ent->worldorigin, BOT_WP_FLAG_SPAWN, false );
      }
      else if ( ent->isSubclassOf( Item ) && ed->solid == SOLID_TRIGGER )
      {
         BotNav_AddWaypoint( ent->worldorigin, BOT_WP_FLAG_ITEM, false );
      }
      else if ( !Q_stricmp( cls, "misc_teleporter" ) || !Q_stricmp( cls, "trigger_teleport" ) )
      {
         Vector tpPos = ent->worldorigin;
         if ( ed->absmax[ 0 ] > ed->absmin[ 0 ] && ed->absmax[ 1 ] > ed->absmin[ 1 ] )
         {
            tpPos.x = 0.5f * ( ed->absmin[ 0 ] + ed->absmax[ 0 ] );
            tpPos.y = 0.5f * ( ed->absmin[ 1 ] + ed->absmax[ 1 ] );
            tpPos.z = ed->absmin[ 2 ] + 8.0f;
            Vector land;
            if ( BotNav_DropToFloor( Vector( tpPos.x, tpPos.y, 0.5f * ( ed->absmin[ 2 ] + ed->absmax[ 2 ] ) ), land ) )
               tpPos = land + Vector( 0, 0, 4.0f );
         }
         int srcWp = BotNav_AddWaypoint( tpPos, BOT_WP_FLAG_TELEPORT, true );
         if ( srcWp >= 0 && ent->Target() && ent->Target()[ 0 ] )
         {
            int dstNum = G_FindTarget( 0, ent->Target() );
            if ( dstNum > 0 )
            {
               Entity *dstEnt = G_GetEntity( dstNum );
               if ( dstEnt )
               {
                  int dstWp = BotNav_AddWaypoint( dstEnt->worldorigin, BOT_WP_FLAG_TELEPORT, true );
                  if ( dstWp >= 0 )
                     BotNav_AddDirectedLink( srcWp, dstWp, 32.0f );
               }
            }
         }
      }
      else if ( !Q_stricmp( cls, "misc_teleporter_dest" ) )
      {
         BotNav_AddWaypoint( ent->worldorigin, BOT_WP_FLAG_TELEPORT, false );
      }
      else if ( !Q_stricmp( cls, "trigger_push" ) || !Q_stricmp( cls, "trigger_pushany" ) )
      {
         if ( ed->absmax[ 0 ] > ed->absmin[ 0 ] && ed->absmax[ 1 ] > ed->absmin[ 1 ] )
         {
            Vector jp( 0.5f * ( ed->absmin[ 0 ] + ed->absmax[ 0 ] ),
                       0.5f * ( ed->absmin[ 1 ] + ed->absmax[ 1 ] ),
                       0.5f * ( ed->absmin[ 2 ] + ed->absmax[ 2 ] ) );
            if ( BotNav_IsUpwardJumpPad( ent, jp ) )
            {
               Vector land;
               if ( BotNav_DropToFloor( jp + Vector( 0, 0, 16.0f ), land ) )
                  jp = land + Vector( 0, 0, 4.0f );
               BotNav_AddWaypoint( jp, BOT_WP_FLAG_JUMPPAD, true );
            }
         }
      }
      else if ( !Q_stricmp( cls, "func_checkpoint" ) )
      {
         if ( ed->absmax[ 0 ] > ed->absmin[ 0 ] && ed->absmax[ 1 ] > ed->absmin[ 1 ] )
         {
            Vector cp( 0.5f * ( ed->absmin[ 0 ] + ed->absmax[ 0 ] ),
                       0.5f * ( ed->absmin[ 1 ] + ed->absmax[ 1 ] ),
                       0.5f * ( ed->absmin[ 2 ] + ed->absmax[ 2 ] ) );
            Vector land;
            if ( BotNav_DropToFloor( cp, land ) )
               BotNav_AddWaypoint( land + Vector( 0, 0, 4.0f ), 0, false );
         }
      }
   }

   BotNav_FloodFill();
   BotNav_SeedLifts();

   // Seed swim links through water toward ladders, lifts, jump pads, and dry shores
   {
      int swimLinked = 0;
      for ( int i = 0; i < s_numWaypoints; i++ )
      {
         qboolean wpInWater = ( BotNav_IsWaterPoint( s_waypoints[ i ].origin + Vector( 0, 0, 8.0f ) ) ||
                                BotNav_IsWaterPoint( s_waypoints[ i ].origin - Vector( 0, 0, 20.0f ) ) ) ? true : false;
         if ( !wpInWater )
            continue;
         for ( int j = 0; j < s_numWaypoints; j++ )
         {
            if ( i == j ) continue;
            Vector dd = s_waypoints[ j ].origin - s_waypoints[ i ].origin;
            float adz = fabsf( dd.z );
            if ( adz > 140.0f ) continue;
            float horiz = sqrtf( dd.x * dd.x + dd.y * dd.y );
            if ( horiz < 24.0f || horiz > 384.0f ) continue;

            qboolean jSpecial = ( s_waypoints[ j ].flags & ( BOT_WP_FLAG_LADDER | BOT_WP_FLAG_LIFT | BOT_WP_FLAG_JUMPPAD ) ) ? true : false;
            qboolean jWater = ( BotNav_IsWaterPoint( s_waypoints[ j ].origin + Vector( 0, 0, 8.0f ) ) ||
                                BotNav_IsWaterPoint( s_waypoints[ j ].origin - Vector( 0, 0, 20.0f ) ) ) ? true : false;
            qboolean jDryShore = ( !jWater && dd.z >= -24.0f && dd.z <= 48.0f ) ? true : false;
            if ( !jSpecial && !jWater && !jDryShore )
               continue;

            Vector a = s_waypoints[ i ].origin + Vector( 0, 0, 32.0f );
            Vector b = s_waypoints[ j ].origin + Vector( 0, 0, 32.0f );
            trace_t tr = G_Trace( a, vec_zero, vec_zero, b, ( Entity * )NULL, MASK_SOLID, "Bot_NavSwimLink" );
            if ( tr.fraction >= 0.92f )
            {
               BotNav_AddDirectedLink( i, j, horiz * ( jSpecial ? 0.9f : 1.15f ) );
               if ( jWater )
                  BotNav_AddDirectedLink( j, i, horiz * 1.15f );
               swimLinked++;
            }
         }
      }
      if ( b_debug && b_debug->value && swimLinked > 0 )
         gi.dprintf( "RadBots: added %d swim links through water\n", swimLinked );
   }

   if ( b_debug && b_debug->value )
   {
      int nLad = 0, nTp = 0, nLift = 0;
      for ( int i = 0; i < s_numWaypoints; i++ )
      {
         if ( s_waypoints[ i ].flags & BOT_WP_FLAG_LADDER ) nLad++;
         if ( s_waypoints[ i ].flags & BOT_WP_FLAG_TELEPORT ) nTp++;
         if ( s_waypoints[ i ].flags & BOT_WP_FLAG_LIFT ) nLift++;
      }
      gi.dprintf( "RadBots: seeded %d runtime waypoints (PathManager nodes: %d, ladder=%d, tp=%d, lift=%d)\n",
                  s_numWaypoints, PathManager.NumNodes(), nLad, nTp, nLift );
   }
}

// Re-check links between waypoints that are still poorly connected, so isolated
// item spots join the graph once nearby breadcrumbs exist.
static float s_lastRelinkTime = 0.0f;
static void BotNav_RelinkSparse( void )
{
   if ( level.time < s_lastRelinkTime + 3.0f )
      return;
   s_lastRelinkTime = level.time;
   for ( int i = 0; i < s_numWaypoints; i++ )
   {
      if ( s_waypoints[ i ].numLinks >= 3 )
         continue;
      for ( int j = 0; j < s_numWaypoints; j++ )
      {
         if ( i == j )
            continue;
         float dist = ( s_waypoints[ j ].origin - s_waypoints[ i ].origin ).length();
         if ( dist > BOT_WP_MAX_LINK_DIST || dist < 1.0f )
            continue;
         if ( Bot_IsWalkableLink( s_waypoints[ i ].origin, s_waypoints[ j ].origin ) )
            BotNav_AddDirectedLink( i, j, dist );
         if ( Bot_IsWalkableLink( s_waypoints[ j ].origin, s_waypoints[ i ].origin ) )
            BotNav_AddDirectedLink( j, i, dist );
      }
   }
}

static void BotNav_RecordBreadcrumbs( void )
{
   BotNav_RelinkSparse();
   if ( level.time < s_lastBreadcrumbTime + 0.5f )
      return;
   s_lastBreadcrumbTime = level.time;

   if ( s_numWaypoints >= BOT_MAX_WAYPOINTS )
      return;

   for ( int i = 0; i < game.maxclients; i++ )
   {
      edict_t *ed = &g_edicts[ i + 1 ];
      if ( !ed->inuse || !ed->entity || !ed->entity->isSubclassOf( Player ) )
         continue;

      Player *pl = ( Player * )ed->entity;
      if ( pl->deadflag != DEAD_NO || !pl->groundentity || pl->waterlevel >= 2 )
         continue;

      if ( BotNav_FindNearest( pl->worldorigin, BOT_WP_MIN_SPACING * 1.15f ) < 0 )
      {
         BotNav_AddWaypoint( pl->worldorigin, 0, true );
      }
   }
}

// A* search over the runtime waypoint graph
static int BotNav_FindPath( int startWp, int goalWp, short *outPath, int maxLen )
{
   if ( startWp < 0 || goalWp < 0 || startWp >= s_numWaypoints || goalWp >= s_numWaypoints )
      return 0;

   if ( startWp == goalWp )
   {
      outPath[ 0 ] = ( short )goalWp;
      return 1;
   }

   static float  gScore[ BOT_MAX_WAYPOINTS ];
   static float  fScore[ BOT_MAX_WAYPOINTS ];
   static short  cameFrom[ BOT_MAX_WAYPOINTS ];
   static byte   state[ BOT_MAX_WAYPOINTS ]; // 0=unvisited, 1=open, 2=closed

   for ( int i = 0; i < s_numWaypoints; i++ )
   {
      gScore[ i ] = 1e9f;
      fScore[ i ] = 1e9f;
      cameFrom[ i ] = -1;
      state[ i ] = 0;
   }

   gScore[ startWp ] = 0.0f;
   fScore[ startWp ] = ( s_waypoints[ goalWp ].origin - s_waypoints[ startWp ].origin ).length();
   state[ startWp ] = 1;

   int iterations = 0;
   while ( iterations++ < BOT_MAX_WAYPOINTS )
   {
      int current = -1;
      float bestF = 1e9f;
      for ( int i = 0; i < s_numWaypoints; i++ )
      {
         if ( state[ i ] == 1 && fScore[ i ] < bestF )
         {
            bestF = fScore[ i ];
            current = i;
         }
      }

      if ( current < 0 )
         break;

      if ( current == goalWp )
      {
         short rev[ BOT_MAX_WAYPOINTS ];
         int revLen = 0;
         int cur = goalWp;
         while ( cur >= 0 && revLen < BOT_MAX_WAYPOINTS )
         {
            rev[ revLen++ ] = ( short )cur;
            if ( cur == startWp )
               break;
            cur = cameFrom[ cur ];
         }

         int count = 0;
         for ( int i = revLen - 1; i >= 0 && count < maxLen; i-- )
         {
            outPath[ count++ ] = rev[ i ];
         }
         return count;
      }

      state[ current ] = 2;
      const BotWaypoint &wp = s_waypoints[ current ];
      for ( int k = 0; k < wp.numLinks; k++ )
      {
         int nb = wp.links[ k ];
         if ( nb < 0 || nb >= s_numWaypoints || state[ nb ] == 2 )
            continue;

         float tentativeG = gScore[ current ] + wp.linkCost[ k ];
         if ( state[ nb ] == 0 || tentativeG < gScore[ nb ] )
         {
            cameFrom[ nb ] = ( short )current;
            gScore[ nb ] = tentativeG;
            fScore[ nb ] = tentativeG + ( s_waypoints[ goalWp ].origin - s_waypoints[ nb ].origin ).length();
            state[ nb ] = 1;
         }
      }
   }

   return 0;
}

//-----------------------------------------------------------------------------
// Weapon Classification & Selection
//-----------------------------------------------------------------------------
static qboolean Bot_IsSplashWeapon( Weapon *w )
{
   if ( !w )
      return false;
   const char *cls = w->getClassname();
   if ( !cls )
      return false;
   if ( !Q_stricmp( cls, "weapon_rocketlauncher" ) ||
        !Q_stricmp( cls, "weapon_shotrocketlauncher" ) ||
        !Q_stricmp( cls, "weapon_quantumdestabilizer" ) )
   {
      return true;
   }
   return false;
}

static float Bot_ScoreWeaponForRange( Weapon *w, float dist )
{
   if ( !w || !w->HasAmmo() )
      return -1000.0f;

   const char *cls = w->getClassname();
   if ( !cls )
      return 10.0f;

   // Never pick explosive splash weapons at close range (prevents self-kill)
   if ( Bot_IsSplashWeapon( w ) )
   {
      if ( dist < 230.0f )
         return -500.0f;
      if ( dist < 680.0f )
         return 92.0f;
      return 70.0f;
   }

   if ( !Q_stricmp( cls, "weapon_highvelocitygun" ) )
      return ( dist < 750.0f ) ? 90.0f : 72.0f;

   if ( !Q_stricmp( cls, "weapon_assaultrifle" ) )
      return ( dist < 850.0f ) ? 86.0f : 76.0f;

   if ( !Q_stricmp( cls, "weapon_shotgun" ) )
   {
      if ( dist < 260.0f ) return 95.0f;
      if ( dist < 500.0f ) return 74.0f;
      return 35.0f;
   }

   if ( !Q_stricmp( cls, "weapon_pulserifle" ) )
      return ( dist < 600.0f ) ? 82.0f : 55.0f;

   if ( !Q_stricmp( cls, "weapon_sniperrifle" ) )
   {
      if ( dist > 550.0f ) return 96.0f;
      if ( dist > 260.0f ) return 68.0f;
      return 40.0f;
   }

   if ( !Q_stricmp( cls, "weapon_magnum" ) )
      return ( dist > 500.0f ) ? 66.0f : 60.0f;

   if ( !Q_stricmp( cls, "weapon_speargun" ) )
      return 52.0f;

   if ( !Q_stricmp( cls, "weapon_stungun" ) )
      return ( dist < 140.0f ) ? 30.0f : 12.0f;

   // Fallback to weapon's own rank
   return 20.0f + ( float )w->Rank();
}

static void Bot_SelectBestWeapon( BotState *bot, Player *pl, float targetDist )
{
   if ( level.time < bot->nextWeaponCheckTime )
      return;
   if ( !pl->CanChangeWeapons() )
      return;

   Weapon *cur = pl->CurrentWeapon();
   if ( cur && ( cur->ChangingWeapons() || cur->Reloading() ) )
      return;

   // Emergency switch immediately if current weapon is empty or unsafe splash at close range
   qboolean urgent = ( !cur || !cur->HasAmmo() || ( Bot_IsSplashWeapon( cur ) && targetDist < 220.0f ) );
   if ( !urgent )
      bot->nextWeaponCheckTime = level.time + 1.0f;
   else
      bot->nextWeaponCheckTime = level.time + 0.3f;

   Weapon *best = cur;
   float bestScore = cur ? Bot_ScoreWeaponForRange( cur, targetDist ) : -999.0f;

   int num = pl->NumWeapons();
   for ( int i = 0; i < num; i++ )
   {
      Weapon *w = pl->WeaponNumber( i );
      if ( !w || !w->HasAmmo() )
         continue;

      float sc = Bot_ScoreWeaponForRange( w, targetDist );
      if ( sc > bestScore + ( urgent ? 0.0f : 8.0f ) )
      {
         bestScore = sc;
         best = w;
      }
   }

   qboolean justPickedBad = false;

   // Occasional human-like bad weapon choice (lower skill = more often).
   // Never overrides an urgent switch and never picks a close-range splash weapon.
   if ( !urgent && level.time >= bot->nextBadWeaponRollTime )
   {
      bot->nextBadWeaponRollTime = level.time + 4.0f + Bot_Rand01() * 4.0f;
      float skillFrac = Bot_GetEffectiveSkill( bot ) / 10.0f;
      float badChance = 0.30f * ( 1.0f - skillFrac ) + 0.02f;
      if ( Bot_Rand01() < badChance )
      {
         Weapon *pick = NULL;
         int seen = 0;
         for ( int i = 0; i < num; i++ )
         {
            Weapon *w = pl->WeaponNumber( i );
            if ( !w || !w->HasAmmo() || w == best )
               continue;
            if ( Bot_IsSplashWeapon( w ) && targetDist < 260.0f )
               continue;
            if ( Bot_ScoreWeaponForRange( w, targetDist ) < 25.0f )
               continue;
            seen++;
            if ( rand() % seen == 0 )
               pick = w; // reservoir sample
         }
         if ( pick )
         {
            best = pick;
            justPickedBad = true;
            bot->badWeaponUntilTime = level.time + 2.5f + Bot_Rand01() * 2.0f;
         }
      }
   }

   // Stick with a bad choice for a little while unless something urgent happens
   if ( !justPickedBad && !urgent && level.time < bot->badWeaponUntilTime && cur && cur->HasAmmo() )
      return;

   if ( best && best != cur )
   {
      pl->ChangeWeapon( best );
   }
}

//-----------------------------------------------------------------------------
// Target Acquisition & Item / Goal Selection
//-----------------------------------------------------------------------------
static Player *Bot_FindBestEnemy( BotState *bot, Player *pl )
{
   Player *best = NULL;
   float bestScore = -1e9f;
   Vector eye = pl->EyePosition();
   Vector forward;
   bot->viewAngles.AngleVectors( &forward, NULL, NULL );

   Entity *prevEnemy = bot->enemy;

   for ( int i = 0; i < game.maxclients; i++ )
   {
      edict_t *ed = &g_edicts[ i + 1 ];
      if ( !ed->inuse || ed == bot->edict || !ed->entity )
         continue;
      if ( !ed->entity->isSubclassOf( Player ) )
         continue;

      Player *other = ( Player * )ed->entity;
      if ( other->deadflag != DEAD_NO || other->health <= 0 || other->takedamage == DAMAGE_NO || other->getMoveType() == MOVETYPE_NOCLIP )
         continue;

      if ( OnSameTeam( pl, other ) )
         continue;

      Vector targetEye = other->worldorigin + Vector( 0, 0, other->viewheight * 0.7f );
      Vector toEnemy = targetEye - eye;
      float dist = toEnemy.length();
      if ( dist > 2400.0f )
         continue;

      // FOV check (wider if already our enemy or very close)
      Vector dir = toEnemy;
      dir.normalize();
      float dot = dir * forward;
      qboolean isCurrent = ( prevEnemy == other );
      if ( !isCurrent && dist > 220.0f && dot < -0.15f )
         continue;

      if ( !Bot_HasLineOfSight( pl, eye, targetEye, other ) )
         continue;

      float score = 2000.0f - dist;
      if ( isCurrent ) score += 250.0f;
      if ( other->health < 40 ) score += 200.0f;
      score += dot * 150.0f;

      if ( score > bestScore )
      {
         bestScore = score;
         best = other;
      }
   }

   return best;
}

static float Bot_ScoreItem( Player *pl, Item *item )
{
   if ( !item || !item->edict || !item->edict->inuse )
      return -1.0f;
   if ( item->edict->solid != SOLID_TRIGGER || item->hidden() )
      return -1.0f;

   float dist = ( item->worldorigin - pl->worldorigin ).length();
   if ( dist > 1800.0f )
      return -1.0f;

   float priority = 0.0f;
   int avgArmor = pl->client ? pl->client->ps.stats[ STAT_ARMOR ] : 0;

   if ( item->isSubclassOf( Health ) )
   {
      if ( pl->health >= pl->max_health )
         return -1.0f;
      if ( pl->health < 40 )      priority = 135.0f;
      else if ( pl->health < 70 ) priority = 90.0f;
      else                        priority = 35.0f;
   }
   else if ( item->isSubclassOf( Armor ) )
   {
      if ( avgArmor >= 85 )
         return -1.0f;
      priority = ( avgArmor < 40 ) ? 95.0f : 55.0f;
   }
   else if ( item->isSubclassOf( Weapon ) )
   {
      const char *cls = item->getClassname();
      qboolean alreadyOwned = ( cls && pl->FindItem( cls ) != NULL );
      if ( !alreadyOwned )
         priority = 105.0f;
      else
         priority = 30.0f;
   }
   else if ( item->isSubclassOf( Ammo ) )
   {
      Weapon *cur = pl->CurrentWeapon();
      if ( !cur || !cur->HasAmmo() || cur->AmmoAvailable() < 15 )
         priority = 65.0f;
      else
         priority = 22.0f;
   }
   else
   {
      return -1.0f;
   }

   return priority - dist * 0.055f;
}

static void BotNav_RebuildSpatialCells( void )
{
   if ( s_numWaypoints <= 0 )
   {
      s_numSpatialCells = 0;
      s_spatialCellBuiltWps = 0;
      return;
   }
   static int cellKeys[ BOT_MAX_SPATIAL_CELLS ];
   static short cellCounts[ BOT_MAX_SPATIAL_CELLS ];
   int nCells = 0;

   for ( int i = 0; i < s_numWaypoints; i++ )
   {
      int gx = ( int )floorf( s_waypoints[ i ].origin.x / 320.0f ) + 512;
      int gy = ( int )floorf( s_waypoints[ i ].origin.y / 320.0f ) + 512;
      int gz = ( int )floorf( s_waypoints[ i ].origin.z / 160.0f ) + 256;
      int key = ( ( gx & 1023 ) << 20 ) | ( ( gy & 1023 ) << 10 ) | ( gz & 1023 );

      int cid = -1;
      for ( int c = 0; c < nCells; c++ )
      {
         if ( cellKeys[ c ] == key )
         {
            cid = c;
            break;
         }
      }
      if ( cid < 0 )
      {
         if ( nCells < BOT_MAX_SPATIAL_CELLS )
         {
            cid = nCells++;
            cellKeys[ cid ] = key;
            cellCounts[ cid ] = 0;
         }
         else
         {
            cid = BOT_MAX_SPATIAL_CELLS - 1;
         }
      }
      s_wpToCell[ i ] = ( short )cid;
      cellCounts[ cid ]++;
   }

   int offset = 0;
   for ( int c = 0; c < nCells; c++ )
   {
      s_cellStart[ c ] = ( short )offset;
      s_cellLen[ c ] = cellCounts[ c ];
      offset += cellCounts[ c ];
      cellCounts[ c ] = 0;
   }
   for ( int i = 0; i < s_numWaypoints; i++ )
   {
      int cid = s_wpToCell[ i ];
      int pos = s_cellStart[ cid ] + cellCounts[ cid ]++;
      if ( pos >= 0 && pos < BOT_MAX_WAYPOINTS )
         s_cellWps[ pos ] = ( short )i;
   }
   s_numSpatialCells = nCells;
   s_spatialCellBuiltWps = s_numWaypoints;
}

static void BotNav_EnsureSpatialCells( void )
{
   if ( s_numWaypoints > 0 && ( s_numSpatialCells == 0 || ( s_numWaypoints - s_spatialCellBuiltWps ) >= 32 ) )
      BotNav_RebuildSpatialCells();
}

static int BotNav_PickRandomSpatialWp( void )
{
   if ( s_numWaypoints <= 0 )
      return -1;
   BotNav_EnsureSpatialCells();
   if ( s_numSpatialCells <= 0 )
      return rand() % s_numWaypoints;
   int c = rand() % s_numSpatialCells;
   if ( s_cellLen[ c ] <= 0 )
      return rand() % s_numWaypoints;
   return s_cellWps[ s_cellStart[ c ] + ( rand() % s_cellLen[ c ] ) ];
}

// Find a reachable vertical connector (ladder, lift, or teleporter) near the bot's current floor
static int BotNav_PickVerticalConnector( const Vector &fromPos, float maxDist )
{
   if ( s_numWaypoints < 2 )
      return -1;
   int startWp = BotNav_FindNearestReachable( fromPos, 512.0f );
   if ( startWp < 0 )
      startWp = BotNav_FindNearest( fromPos, 600.0f );
   if ( startWp < 0 )
      return -1;

   static byte  seen[ BOT_MAX_WAYPOINTS ];
   static short queue[ BOT_MAX_WAYPOINTS ];
   memset( seen, 0, sizeof( seen ) );
   int qh = 0, qt = 0;
   seen[ startWp ] = 1;
   queue[ qt++ ] = ( short )startWp;

   const int vertMask = ( BOT_WP_FLAG_LADDER | BOT_WP_FLAG_LIFT | BOT_WP_FLAG_TELEPORT | BOT_WP_FLAG_JUMPPAD );
   int best = -1;
   float bestScore = 1e9f;

   while ( qh < qt )
   {
      int c = queue[ qh++ ];
      if ( c != startWp && ( s_waypoints[ c ].flags & vertMask ) )
      {
         Vector d = s_waypoints[ c ].origin - fromPos;
         float adz = fabsf( d.z );
         d.z = 0.0f;
         float dist = d.length();
         if ( dist >= 48.0f && dist <= maxDist && adz <= 140.0f )
         {
            // Prefer connectors that have a link going upward
            qboolean goesUp = false;
            for ( int k = 0; k < s_waypoints[ c ].numLinks; k++ )
            {
               int nb = s_waypoints[ c ].links[ k ];
               if ( nb >= 0 && nb < s_numWaypoints && s_waypoints[ nb ].origin.z > s_waypoints[ c ].origin.z + 64.0f )
               {
                  goesUp = true;
                  break;
               }
            }
            float sc = dist + ( goesUp ? 0.0f : 300.0f );
            if ( sc < bestScore )
            {
               bestScore = sc;
               best = c;
            }
         }
      }
      for ( int k = 0; k < s_waypoints[ c ].numLinks; k++ )
      {
         int nb = s_waypoints[ c ].links[ k ];
         if ( nb >= 0 && nb < s_numWaypoints && !seen[ nb ] )
         {
            seen[ nb ] = 1;
            queue[ qt++ ] = ( short )nb;
         }
      }
   }
   return best;
}

// Pick a reachable waypoint at least minDist away (and outside avoidRadius of avoidPos)
// so stuck or lingering bots route cleanly out of the current corner or room.
static int BotNav_PickEscapeWaypoint( const Vector &fromPos, float minDist, const Vector &avoidPos, float avoidRadius )
{
   if ( s_numWaypoints < 2 )
      return -1;
   BotNav_EnsureSpatialCells();

   int startWp = BotNav_FindNearestReachable( fromPos, 512.0f );
   if ( startWp < 0 )
      startWp = BotNav_FindNearest( fromPos, 600.0f );
   if ( startWp < 0 )
      return -1;

   static byte  seen[ BOT_MAX_WAYPOINTS ];
   static short queue[ BOT_MAX_WAYPOINTS ];
   memset( seen, 0, sizeof( seen ) );
   int qh = 0, qt = 0;
   seen[ startWp ] = 1;
   queue[ qt++ ] = ( short )startWp;

   int chosen = -1;
   float totalWeight = 0.0f;
   int farthest = -1;
   float farthestD = -1.0f;

   while ( qh < qt )
   {
      int c = queue[ qh++ ];
      if ( c != startWp )
      {
         Vector d = s_waypoints[ c ].origin - fromPos;
         d.z = 0.0f;
         float dist = d.length();

         qboolean tooCloseAvoid = false;
         if ( avoidRadius > 0.0f )
         {
            Vector da = s_waypoints[ c ].origin - avoidPos;
            da.z = 0.0f;
            if ( da.length() < avoidRadius )
               tooCloseAvoid = true;
         }

         if ( !tooCloseAvoid && dist > farthestD )
         {
            farthestD = dist;
            farthest = c;
         }
         float dz = fabsf( s_waypoints[ c ].origin.z - fromPos.z );
         qboolean diffFloor = ( dz >= 120.0f ) ? true : false;
         if ( !tooCloseAvoid && ( dist >= minDist || ( diffFloor && dist >= 160.0f ) ) )
         {
            // Weight inversely by spatial cell density so dense central rooms do not dominate roam picks
            int cid = ( c < s_spatialCellBuiltWps ) ? s_wpToCell[ c ] : -1;
            float cellDenom = ( cid >= 0 && cid < s_numSpatialCells && s_cellLen[ cid ] > 0 ) ? ( float )s_cellLen[ cid ] : 1.0f;
            float weight = ( diffFloor ? 3.0f : 1.0f ) / cellDenom;
            totalWeight += weight;
            if ( Bot_Rand01() * totalWeight < weight )
               chosen = c;
         }
      }
      for ( int k = 0; k < s_waypoints[ c ].numLinks; k++ )
      {
         int nb = s_waypoints[ c ].links[ k ];
         if ( nb >= 0 && nb < s_numWaypoints && !seen[ nb ] )
         {
            seen[ nb ] = 1;
            queue[ qt++ ] = ( short )nb;
         }
      }
   }

   return ( chosen >= 0 ) ? chosen : farthest;
}

// Pick a reachable escape waypoint in a different direction from 'avoidDir' (if non-zero)
static int BotNav_PickEscapeWaypointDir( const Vector &fromPos, float minDist, const Vector &avoidPos, float avoidRadius, const Vector &avoidDir )
{
   if ( avoidDir.length() < 0.5f || s_numWaypoints < 2 )
      return BotNav_PickEscapeWaypoint( fromPos, minDist, avoidPos, avoidRadius );

   int startWp = BotNav_FindNearestReachable( fromPos, 512.0f );
   if ( startWp < 0 )
      startWp = BotNav_FindNearest( fromPos, 600.0f );
   if ( startWp < 0 )
      return -1;

   static byte  seen[ BOT_MAX_WAYPOINTS ];
   static short queue[ BOT_MAX_WAYPOINTS ];
   memset( seen, 0, sizeof( seen ) );
   int qh = 0, qt = 0;
   seen[ startWp ] = 1;
   queue[ qt++ ] = ( short )startWp;

   int chosen = -1;
   int goodCount = 0;
   while ( qh < qt )
   {
      int c = queue[ qh++ ];
      if ( c != startWp )
      {
         Vector d = s_waypoints[ c ].origin - fromPos;
         float dz = fabsf( d.z );
         d.z = 0.0f;
         float dist = d.length();
         qboolean tooCloseAvoid = false;
         if ( avoidRadius > 0.0f )
         {
            Vector da = s_waypoints[ c ].origin - avoidPos;
            da.z = 0.0f;
            if ( da.length() < avoidRadius )
               tooCloseAvoid = true;
         }
         if ( !tooCloseAvoid && ( dist >= minDist || ( dz >= 120.0f && dist >= 220.0f ) ) && dist > 1.0f )
         {
            Vector nd = d * ( 1.0f / dist );
            if ( ( nd * avoidDir ) < 0.25f )
            {
               goodCount++;
               if ( ( rand() % goodCount ) == 0 )
                  chosen = c;
            }
         }
      }
      for ( int k = 0; k < s_waypoints[ c ].numLinks; k++ )
      {
         int nb = s_waypoints[ c ].links[ k ];
         if ( nb >= 0 && nb < s_numWaypoints && !seen[ nb ] )
         {
            seen[ nb ] = 1;
            queue[ qt++ ] = ( short )nb;
         }
      }
   }
   return ( chosen >= 0 ) ? chosen : BotNav_PickEscapeWaypoint( fromPos, minDist, avoidPos, avoidRadius );
}

static void Bot_PlanPathTo( BotState *bot, Player *pl, const Vector &dest )
{
   Bot_ClearAllPaths( bot );
   bot->wpPathPartial = false;
   bot->nextPathPlanTime = level.time + 1.0f;

   // Tier 1: SiN's native PathManager (if the map has info_pathnode / .pth)
   if ( PathManager.NumNodes() > 0 )
   {
      StandardMovePath finder;
      finder.heuristic.setSize( pl->size );
      Path *p = finder.FindPath( pl->worldorigin, dest );
      if ( p && p->NumNodes() > 0 )
      {
         bot->nativePath = p;
         bot->nativePathIdx = 1;
         return;
      }
      if ( p )
         delete p;
   }

   // Tier 2: Runtime waypoint graph A*
   if ( s_numWaypoints > 1 )
   {
      int startWp = BotNav_FindNearestReachable( pl->worldorigin, 512.0f );
      int goalWp  = BotNav_FindNearestReachable( dest, 512.0f );
      if ( startWp >= 0 && startWp == goalWp )
      {
         bot->wpPath[ 0 ] = ( short )goalWp;
         bot->wpPathLen = 1;
         bot->wpPathIdx = 0;
      }
      else if ( startWp >= 0 && goalWp >= 0 && startWp != goalWp )
      {
         bot->wpPathLen = BotNav_FindPath( startWp, goalWp, bot->wpPath, BOT_WP_MAX_PATH_LEN );
         bot->wpPathIdx = 0;

         // No full route: follow the graph as far as it goes toward the goal instead of
         // walking straight into the wall between here and the goal.
         if ( bot->wpPathLen == 0 && startWp >= 0 )
         {
            byte  seen[ BOT_MAX_WAYPOINTS ];
            short queue[ BOT_MAX_WAYPOINTS ];
            short from[ BOT_MAX_WAYPOINTS ];
            memset( seen, 0, sizeof( seen ) );
            int qh = 0, qt = 0;
            seen[ startWp ] = 1;
            from[ startWp ] = -1;
            queue[ qt++ ] = ( short )startWp;
            Vector goalRef = ( goalWp >= 0 ) ? s_waypoints[ goalWp ].origin : dest;
            int   best = startWp;
            float bestD = ( s_waypoints[ startWp ].origin - goalRef ).length();
            float startD = bestD;
            while ( qh < qt )
            {
               int c = queue[ qh++ ];
               float d = ( s_waypoints[ c ].origin - goalRef ).length();
               if ( d < bestD )
               {
                  bestD = d;
                  best = c;
               }
               for ( int k = 0; k < s_waypoints[ c ].numLinks; k++ )
               {
                  int nb = s_waypoints[ c ].links[ k ];
                  if ( nb >= 0 && nb < s_numWaypoints && !seen[ nb ] )
                  {
                     seen[ nb ] = 1;
                     from[ nb ] = ( short )c;
                     queue[ qt++ ] = ( short )nb;
                  }
               }
            }
            if ( best != startWp && bestD < startD - 96.0f )
            {
               short rev[ BOT_MAX_WAYPOINTS ];
               int revLen = 0;
               int cur = best;
               while ( cur >= 0 && revLen < BOT_MAX_WAYPOINTS )
               {
                  rev[ revLen++ ] = ( short )cur;
                  if ( cur == startWp )
                     break;
                  cur = from[ cur ];
               }
               int count = 0;
               for ( int i = revLen - 1; i >= 0 && count < BOT_WP_MAX_PATH_LEN; i-- )
                  bot->wpPath[ count++ ] = rev[ i ];
               bot->wpPathLen = count;
               bot->wpPathPartial = true;
            }
         }
      }
   }
}

static void Bot_ChooseGoal( BotState *bot, Player *pl, Player *visibleEnemy )
{
   // Urgent health check overrides roaming and distant combat.
   // Aggressive bots tough it out longer; cautious bots break off sooner.
   float healthBreak = 45.0f;
   if ( bot->personality == BOT_PERS_AGGRESSIVE ) healthBreak = 30.0f;
   else if ( bot->personality == BOT_PERS_CAUTIOUS ) healthBreak = 55.0f;
   qboolean lowHealth = ( pl->health < healthBreak );
   qboolean retreating = ( level.time < bot->retreatUntilTime );
   if ( retreating )
      lowHealth = true;

   if ( visibleEnemy && !lowHealth )
   {
      bot->goalType = BOT_GOAL_ENEMY;
      bot->goalEntity = visibleEnemy;
      bot->goalPos = visibleEnemy->worldorigin;
      return;
   }

   // Locked onto a water-exit ladder: ignore item and roam goals until back on the deck
   if ( bot->waterLadderLocked && !visibleEnemy )
   {
      bot->goalType = BOT_GOAL_ROAM;
      bot->goalEntity = NULL;
      bot->goalPos = bot->waterLadderPos;
      bot->nextGoalEvalTime = level.time + 1.0f;
      return;
   }

   // Active wing relocation: don't let item pickups pull the bot back into the wing it is leaving
   if ( bot->relocActive && !visibleEnemy && !lowHealth && bot->goalType == BOT_GOAL_ROAM )
   {
      return;
   }

   if ( level.time < bot->nextGoalEvalTime && bot->goalType != BOT_GOAL_NONE )
   {
      // Refresh goal position if tracking an entity
      if ( bot->goalEntity )
      {
         Entity *ge = bot->goalEntity;
         if ( ge->edict && ge->edict->inuse && ( !ge->isSubclassOf( Item ) || ( ge->edict->solid == SOLID_TRIGGER && !ge->hidden() ) ) )
         {
            bot->goalPos = ge->worldorigin;
            return;
         }
      }
      else if ( ( bot->goalPos - pl->worldorigin ).length() > 64.0f )
      {
         return;
      }
   }

   bot->nextGoalEvalTime = level.time + 1.5f;

   // Campers: hold a spot, watch it, and leave when pushed off it, hurt, or when it goes quiet.
   if ( bot->personality == BOT_PERS_CAMPER && !lowHealth && level.time >= bot->campLeaveUntil &&
        level.time >= bot->stuckAvoidUntil )
   {
      if ( bot->campSet )
      {
         Vector dc = bot->campPos - pl->worldorigin;
         dc.z = 0.0f;
         qboolean atSpot = dc.length() < 90.0f;
         if ( atSpot )
         {
            if ( bot->campArrivedTime <= 0.0f )
            {
               bot->campArrivedTime = level.time;
               bot->campQuietSince = level.time;
            }
            if ( bot->enemy && ( level.time - bot->lastEnemySeenTime ) < 2.0f )
               bot->campQuietSince = level.time;
            // Spot went quiet for a while, or held it long enough: move to a new spot.
            if ( level.time - bot->campQuietSince > 12.0f || level.time - bot->campArrivedTime > 35.0f )
            {
               bot->campSet = false;
               bot->campLeaveUntil = level.time + 6.0f;
            }
         }
         else if ( bot->campArrivedTime > 0.0f )
         {
            // Pushed away from the spot: give it up for a bit and roam.
            bot->campSet = false;
            bot->campLeaveUntil = level.time + 5.0f;
         }
      }
      if ( !bot->campSet && level.time >= bot->campLeaveUntil && s_numWaypoints > 0 )
      {
         int best = -1;
         float bestD = -1.0f;
         for ( int tries = 0; tries < 10; tries++ )
         {
            int cand = BotNav_PickRandomSpatialWp();
            float d = ( s_waypoints[ cand ].origin - pl->worldorigin ).length();
            if ( d > 250.0f && d < 1400.0f && d > bestD )
            {
               bestD = d;
               best = cand;
            }
         }
         if ( best < 0 )
            best = BotNav_PickRandomSpatialWp();
         bot->campPos = s_waypoints[ best ].origin;
         bot->campSet = true;
         bot->campArrivedTime = 0.0f;
         bot->campQuietSince = level.time;
      }
      if ( bot->campSet )
      {
         bot->goalType = BOT_GOAL_ROAM;
         bot->goalEntity = NULL;
         bot->goalPos = bot->campPos;
         bot->nextGoalEvalTime = level.time + 1.0f;
         Bot_PlanPathTo( bot, pl, bot->goalPos );
         return;
      }
   }
   else if ( bot->personality == BOT_PERS_CAMPER && lowHealth )
   {
      bot->campSet = false;
      bot->campLeaveUntil = level.time + 4.0f;
   }

   // Quiet-combat check: when healthy and haven't seen an enemy for a while, stop
   // chasing minor pickups in an empty wing and go roam toward action instead.
   float quietTime = level.time - bot->lastEnemySeenTime;
   float quietThresh = 10.0f;
   if ( bot->personality == BOT_PERS_AGGRESSIVE ) quietThresh = 7.5f;
   else if ( bot->personality == BOT_PERS_CAUTIOUS ) quietThresh = 13.0f;
   else if ( bot->personality == BOT_PERS_CAMPER ) quietThresh = 16.0f;
   qboolean quietRoam = ( quietTime > quietThresh && !lowHealth && pl->health >= 65.0f ) ? true : false;

   // Look for best available pickup item
   Item *bestItem = NULL;
   float bestItemScore = quietRoam ? 58.0f : 5.0f;
   for ( edict_t *ed = active_edicts.next; ed != &active_edicts; ed = ed->next )
   {
      if ( !ed->inuse || !ed->entity || ed->solid != SOLID_TRIGGER )
         continue;
      if ( !ed->entity->isSubclassOf( Item ) )
         continue;

      Item *it = ( Item * )ed->entity;
      if ( level.time < bot->stuckAvoidUntil )
      {
         Vector away = it->worldorigin - bot->stuckAvoidPos;
         away.z = 0.0f;
         if ( away.length() < 160.0f )
            continue;
      }
      if ( level.time < bot->highGoalAvoidUntil )
      {
         Vector haway = it->worldorigin - bot->highGoalAvoidPos;
         if ( haway.length() < 220.0f )
            continue;
      }
      if ( level.time < bot->regionAvoidUntil && !lowHealth )
      {
         Vector raway = it->worldorigin - bot->regionAvoidPos;
         float rdz = fabsf( raway.z );
         raway.z = 0.0f;
         if ( raway.length() < 620.0f && rdz < 160.0f )
            continue;
      }
      float sc = Bot_ScoreItem( pl, it );
      if ( sc > bestItemScore )
      {
         bestItemScore = sc;
         bestItem = it;
      }
   }

   if ( bestItem )
   {
      bot->goalType = BOT_GOAL_ITEM;
      bot->goalEntity = bestItem;
      bot->goalPos = bestItem->worldorigin;
      Bot_PlanPathTo( bot, pl, bot->goalPos );
      qboolean itemWellAbove = ( bestItem->worldorigin.z - pl->worldorigin.z > 88.0f ) ? true : false;
      qboolean usablePath = ( ( bot->wpPathLen > 0 && !( itemWellAbove && bot->wpPathPartial ) ) ||
                              bot->nativePath ||
                              Bot_IsWalkableLink( pl->worldorigin, bestItem->worldorigin ) ) ? true : false;
      if ( usablePath )
         return;
      // Unreachable item: fall through to roaming instead of walking into a wall or standing underneath it
      bot->goalType = BOT_GOAL_NONE;
      bot->goalEntity = NULL;
   }

   // Pursue recently seen enemy around corners (hunt). Aggressive bots chase longer.
   float huntTime = 5.0f;
   if ( bot->personality == BOT_PERS_AGGRESSIVE ) huntTime = 8.0f;
   else if ( bot->personality == BOT_PERS_CAUTIOUS ) huntTime = 3.5f;
   if ( !retreating && bot->enemy && ( level.time - bot->lastEnemySeenTime ) < huntTime )
   {
      bot->goalType = BOT_GOAL_ENEMY;
      bot->goalEntity = bot->enemy;
      bot->goalPos = bot->lastEnemyPos;
      Bot_PlanPathTo( bot, pl, bot->goalPos );
      return;
   }

   // Roam to a random waypoint or PathManager node
   bot->goalType = BOT_GOAL_ROAM;
   bot->goalEntity = NULL;

   if ( PathManager.NumNodes() > 2 )
   {
      int idx = rand() % PathManager.NumNodes();
      PathNode *node = AI_GetNode( idx );
      if ( node )
      {
         bot->goalPos = node->worldorigin;
         Bot_PlanPathTo( bot, pl, bot->goalPos );
         return;
      }
   }

   if ( s_numWaypoints > 0 )
   {
      // When fighting is quiet, sometimes head toward recent combat noise if it isn't already crowded
      if ( quietRoam && ( level.time - s_lastCombatTime ) < 15.0f && Bot_Rand01() < 0.35f )
      {
         Vector toNoise = s_lastCombatPos - pl->worldorigin;
         float noiseDist = toNoise.length();
         qboolean inAvoid = false;
         if ( level.time < bot->regionAvoidUntil )
         {
            Vector ra = s_lastCombatPos - bot->regionAvoidPos;
            float rdz = fabsf( ra.z );
            ra.z = 0.0f;
            if ( ra.length() < 360.0f && rdz < 120.0f )
               inAvoid = true;
         }
         int botsNearCombat = 0;
         for ( int bi = 0; bi < MAX_CLIENTS; bi++ )
         {
            if ( bi == bot->slot || !s_bots[ bi ].active || !s_bots[ bi ].edict || !s_bots[ bi ].edict->entity )
               continue;
            Player *other = ( Player * )s_bots[ bi ].edict->entity;
            if ( other->deadflag != DEAD_NO )
               continue;
            if ( ( other->worldorigin - s_lastCombatPos ).length() < 400.0f )
               botsNearCombat++;
         }
         if ( noiseDist > 280.0f && !inAvoid && botsNearCombat < 2 )
         {
            bot->goalPos = s_lastCombatPos;
            bot->nextGoalEvalTime = level.time + 4.5f;
            Bot_PlanPathTo( bot, pl, bot->goalPos );
            if ( bot->wpPathLen > 0 || bot->nativePath )
               return;
         }
      }

      // Roam toward a reachable waypoint in another part of the map (or another floor)
      int idx = -1;
      if ( level.time < bot->regionAvoidUntil )
      {
         idx = BotNav_PickEscapeWaypoint( pl->worldorigin, 550.0f, bot->regionAvoidPos, 440.0f );
      }
      else if ( quietRoam )
      {
         idx = BotNav_PickEscapeWaypoint( pl->worldorigin, 600.0f, pl->worldorigin, 0.0f );
      }

      if ( idx < 0 )
      {
         int fallback = BotNav_PickRandomSpatialWp();
         float fallbackDist = -1.0f;
         for ( int tries = 0; tries < 24; tries++ )
         {
            int cand = BotNav_PickRandomSpatialWp();
            if ( cand < 0 ) break;
            if ( cand == bot->lastRoamWp && s_numWaypoints > 1 )
               continue;
            Vector fromHere = s_waypoints[ cand ].origin - pl->worldorigin;
            float dz = fabsf( fromHere.z );
            fromHere.z = 0.0f;
            float dHere = fromHere.length();
            if ( level.time < bot->stuckAvoidUntil )
            {
               Vector away = s_waypoints[ cand ].origin - bot->stuckAvoidPos;
               away.z = 0.0f;
               if ( away.length() < 260.0f )
                  continue;
            }
            if ( level.time < bot->regionAvoidUntil )
            {
               Vector ra = s_waypoints[ cand ].origin - bot->regionAvoidPos;
               float rdz = fabsf( ra.z );
               ra.z = 0.0f;
               if ( ra.length() < 620.0f && rdz < 160.0f )
                  continue;
            }
            if ( level.time < bot->highGoalAvoidUntil )
            {
               Vector haway = s_waypoints[ cand ].origin - bot->highGoalAvoidPos;
               if ( haway.length() < 220.0f )
                  continue;
            }
            if ( dHere > fallbackDist )
            {
               fallbackDist = dHere;
               fallback = cand;
            }
            if ( dHere > 450.0f || dz > 120.0f )
            {
               idx = cand;
               break;
            }
         }
         if ( idx < 0 )
            idx = fallback;
      }
      bot->lastRoamWp = idx;
      bot->goalPos = s_waypoints[ idx ].origin;
      Bot_PlanPathTo( bot, pl, bot->goalPos );
      return;
   }

   // Fallback: pick a point ahead in a random direction
   float yaw = Bot_Rand01() * 360.0f;
   Vector dir( cosf( yaw * ( float )( M_PI / 180.0 ) ), sinf( yaw * ( float )( M_PI / 180.0 ) ), 0.0f );
   bot->goalPos = pl->worldorigin + dir * 400.0f;
}

static Vector Bot_GetNextMoveTarget( BotState *bot, Player *pl )
{
   // Advance Tier 1 native PathManager path
   if ( bot->nativePath )
   {
      int num = bot->nativePath->NumNodes();
      while ( bot->nativePathIdx <= num )
      {
         PathNode *pn = bot->nativePath->GetNode( bot->nativePathIdx );
         if ( !pn )
         {
            bot->nativePathIdx++;
            continue;
         }
         Vector d = pn->worldorigin - pl->worldorigin;
         d.z = 0.0f;
         if ( d.length() < 48.0f )
         {
            bot->nativePathIdx++;
            continue;
         }
         return pn->worldorigin;
      }
      Bot_ClearNativePath( bot );
   }

   // Advance Tier 2 runtime waypoint A* path
   if ( bot->wpPathLen > 0 )
   {
      while ( bot->wpPathIdx < bot->wpPathLen )
      {
         int wpIdx = bot->wpPath[ bot->wpPathIdx ];
         if ( wpIdx < 0 || wpIdx >= s_numWaypoints )
         {
            bot->wpPathIdx++;
            continue;
         }
         Vector wpPos = s_waypoints[ wpIdx ].origin;
         Vector d = wpPos - pl->worldorigin;
         float horiz = sqrtf( d.x * d.x + d.y * d.y );
         qboolean vertWp = ( s_waypoints[ wpIdx ].flags & ( BOT_WP_FLAG_LADDER | BOT_WP_FLAG_LIFT ) ) ? true : false;
         float hLim = vertWp ? 44.0f : 52.0f;
         float zLim = vertWp ? 36.0f : 64.0f;
         if ( horiz < hLim && fabsf( d.z ) < zLim )
         {
            bot->wpPathIdx++;
            continue;
         }
         return wpPos;
      }
      bot->wpPathLen = 0;
      bot->wpPathIdx = 0;
   }

   return bot->goalPos;
}

//-----------------------------------------------------------------------------
// Local Steering, Obstacle / Door / Hazard Avoidance, & Per-Frame AI
//-----------------------------------------------------------------------------
// v21: gluttony-only pool lift exits and pool-edge avoidance.
#ifdef BOT21_TRACE
#define BOT21_LOG(...) gi.dprintf( __VA_ARGS__ )
#else
#define BOT21_LOG(...) do {} while ( 0 )
#endif

struct Bot21State
{
   int    phase;       // 0 idle, 1 leaving lift, 2 moving inland, 3 recently escaped
   int    route;       // 0/1 southeast, 2 west
   float  started;
   float  landed;
   float  lastTime;
   qboolean viaDone;
};
static Bot21State s_bot21[ MAX_CLIENTS ];

static void Bot22_Reset( BotState *bot );
static void Bot21_Reset( BotState *bot )
{
   Bot22_Reset( bot );
   {
      int idx21 = ( int )( bot - s_bots );
      if ( idx21 >= 0 && idx21 < MAX_CLIENTS )
         memset( &s_bot21[ idx21 ], 0, sizeof( s_bot21[ idx21 ] ) );
   }
}

static int Bot21_Contents( const Vector &p )
{
   return gi.pointcontents( const_cast<float *>( p.vec3() ) );
}

static float Bot21_Dist( const Vector &a, const Vector &b )
{
   float x = a.x - b.x, y = a.y - b.y;
   return sqrtf( x * x + y * y );
}

static qboolean Bot21_Clear( Player *pl, const Vector &a, const Vector &b, float radius )
{
   Vector p( a.x, a.y, -360.0f ), q( b.x, b.y, -360.0f );
   trace_t tr = G_Trace( p, Vector( -radius, -radius, -8 ), Vector( radius, radius, 8 ), q,
                         ( Entity * )NULL, MASK_SOLID, "Bot21_Clear" );
   return ( !tr.startsolid && !tr.allsolid && tr.fraction >= 0.99f ) ? true : false;
}

static qboolean Bot21_DryLanding( const Vector &p )
{
   Vector a( p.x, p.y, -350.0f ), b( p.x, p.y, -410.0f );
   trace_t tr = G_Trace( a, vec_zero, vec_zero, b, ( Entity * )NULL, MASK_SOLID, "Bot21_Landing" );
   if ( tr.startsolid || tr.fraction >= 1.0f || fabsf( tr.endpos[ 2 ] + 384.0f ) > 12.0f )
      return false;
   Vector land( tr.endpos[ 0 ], tr.endpos[ 1 ], tr.endpos[ 2 ] + 4.0f );
   return ( !( Bot21_Contents( land ) & CONTENTS_WATER ) && !Bot_IsHazardAt( land ) ) ? true : false;
}

static Vector Bot21_Landing( int route )
{
   if ( route == 0 ) return Vector( -1890.0f, -335.0f, -384.0f );
   if ( route == 1 ) return Vector( -1888.0f, -409.0f, -384.0f );
   return Vector( -2318.0f, -53.0f, -384.0f );
}

static int Bot21_PickRoute( Player *pl )
{
   Vector p = pl->worldorigin;
   Vector first = Bot21_Landing( 0 );
   if ( Bot21_DryLanding( first ) && Bot21_Clear( pl, p, first, 4.0f ) )
      return 0;
   // The second southern landing is reached by turning after entering the corridor.
   Vector second = Bot21_Landing( 1 );
   if ( Bot21_DryLanding( second ) &&
        ( Bot21_Clear( pl, p, second, 4.0f ) ||
          ( Bot21_Clear( pl, p, first, 4.0f ) && Bot21_Clear( pl, first, second, 4.0f ) ) ) )
      return 1;
   Vector west = Bot21_Landing( 2 );
   Vector via( -2160.0f, -60.0f, -384.0f );
   if ( Bot21_DryLanding( west ) &&
        ( Bot21_Clear( pl, p, west, 4.0f ) ||
          ( Bot21_Clear( pl, p, via, 4.0f ) && Bot21_Clear( pl, via, west, 4.0f ) ) ) )
      return 2;
   // Last resort: the preferred known successful jump.
   if ( Bot21_DryLanding( first ) ) return 0;
   if ( Bot21_DryLanding( west ) ) return 2;
   return -1;
}

// Returns true only when the sampled column drops into the specified pool.
static qboolean Bot21_WaterColumn( const Vector &p, float fromZ, qboolean upper )
{
   if ( upper )
   {
      if ( p.x < -1560.0f || p.x > -936.0f || p.y < 680.0f || p.y > 1300.0f )
         return false;
   }
   else
   {
      if ( p.x < -2260.0f || p.x > -1780.0f || p.y < -340.0f || p.y > 180.0f )
         return false;
   }
   Vector a( p.x, p.y, fromZ + 24.0f );
   Vector b( p.x, p.y, fromZ - 320.0f );
   trace_t tr = G_Trace( a, vec_zero, vec_zero, b, ( Entity * )NULL, MASK_SOLID, "Bot21_WaterDown" );
   if ( tr.startsolid || tr.allsolid )
      return false;
   float floorZ = tr.endpos[ 2 ];
   if ( fromZ - floorZ < 48.0f )
      return false;
   for ( float z = fromZ; z >= floorZ; z -= 12.0f )
   {
      if ( Bot21_Contents( Vector( p.x, p.y, z ) ) & CONTENTS_WATER )
         return true;
   }
   return ( Bot21_Contents( Vector( p.x, p.y, floorZ + 2.0f ) ) & CONTENTS_WATER ) ? true : false;
}

static qboolean Bot21_PoolDirection( Player *pl, const Vector &dir, float dist, qboolean upper )
{
   Vector p = pl->worldorigin;
   Vector a = p + Vector( 0, 0, 24.0f );
   Vector b = a + dir * dist;
   trace_t wall = G_Trace( a, vec_zero, vec_zero, b, ( Entity * )NULL, MASK_SOLID, "Bot21_PoolWall" );
   float reach = dist;
   if ( !wall.startsolid && wall.fraction < 1.0f )
      reach = dist * wall.fraction;
   Vector side( -dir.y, dir.x, 0.0f );
   for ( float d = 12.0f; d <= reach + 0.1f; d += 12.0f )
   {
      Vector q = p + dir * d;
      if ( Bot21_WaterColumn( q, p.z, upper ) )
         return true;
      // Check a little to either side so the player hull does not slip off the edge.
      if ( d >= 24.0f )
      {
         if ( Bot21_WaterColumn( q + side * 8.0f, p.z, upper ) &&
              Bot21_WaterColumn( q - side * 8.0f, p.z, upper ) )
            return true;
      }
   }
   return false;
}

static void Bot21_SetMove( BotState *bot, float &fwd, float &side, const Vector &dir, float speed )
{
   Vector f, r;
   bot->viewAngles.AngleVectors( &f, &r, NULL );
   f.z = 0.0f;
   r.z = 0.0f;
   if ( f.length() > 0.001f ) f.normalize();
   if ( r.length() > 0.001f ) r.normalize();
   fwd  = ( dir * f ) * speed;
   side = ( dir * r ) * speed;
}

static void Bot21_FinishEscape( BotState *bot, Player *pl, int route )
{
   Vector p = pl->worldorigin;
   int best = -1;
   float bestScore = 1e9f;
   for ( int i = 0; i < s_numWaypoints; i++ )
   {
      Vector w = s_waypoints[ i ].origin;
      if ( fabsf( w.z + 384.0f ) > 24.0f || s_waypoints[ i ].numLinks <= 0 )
         continue;
      if ( Bot21_Contents( w + Vector( 0, 0, 4.0f ) ) & CONTENTS_WATER )
         continue;
      float d = Bot21_Dist( p, w );
      if ( route < 2 )
      {
         if ( p.x > -1650.0f )
         {
            if ( w.y > -620.0f || w.y < -1100.0f || w.x < -1650.0f || w.x > -1250.0f )
               continue;
         }
         else if ( w.y > -500.0f || w.y < -800.0f || w.x < -2150.0f || w.x > -1600.0f )
            continue;
      }
      else
      {
         if ( w.x > -2360.0f || w.x < -2550.0f || w.y < -150.0f || w.y > 40.0f )
            continue;
      }
      float score = fabsf( d - 180.0f );
      if ( score < bestScore )
      {
         bestScore = score;
         best = i;
      }
   }
   Bot_ClearAllPaths( bot );
   bot->waterLadderLocked = false;
   bot->waterLadderUntil = 0.0f;
   bot->waterLadderStraight = false;
   bot->waterExitType = 0;
   bot->unstuckUntilTime = 0.0f;
   bot->stuckStreak = 0;
   bot->stuckCheckOrigin = p;
   bot->stuckCheckTime = level.time + 1.0f;
   bot->relocActive = false;
   bot->wallFollowUntil = 0.0f;
   if ( best >= 0 )
   {
      bot->goalType = BOT_GOAL_ROAM;
      bot->goalEntity = NULL;
      bot->goalPos = s_waypoints[ best ].origin;
      bot->lastRoamWp = best;
      bot->nextGoalEvalTime = level.time + 4.0f;
      Bot_PlanPathTo( bot, pl, bot->goalPos );
   }
   else
   {
      bot->goalType = BOT_GOAL_NONE;
      bot->nextGoalEvalTime = 0.0f;
   }
}

static void Bot21_GluttonyMove( BotState *bot, Player *pl, usercmd_t *ucmd,
                               float &desiredFwd, float &desiredSide, qboolean &wantJump, qboolean onLadder )
{
   int idx = ( int )( bot - s_bots );
   if ( idx < 0 || idx >= MAX_CLIENTS )
      return;
   Bot21State &st = s_bot21[ idx ];
   if ( level.time + 0.01f < st.lastTime )
      memset( &st, 0, sizeof( st ) );
   st.lastTime = level.time;
   Vector p = pl->worldorigin;

   Entity *ground = ( pl->groundentity && pl->groundentity->entity ) ? pl->groundentity->entity : NULL;
   qboolean onLift = ( ground && ground->TargetName() && !Q_stricmp( ground->TargetName(), "savelift" ) ) ? true : false;

   if ( onLift )
   {
      if ( p.z < -386.0f )
      {
         // Release jump while ascending so it can trigger immediately at the top.
         if ( st.phase != 1 )
         {
            wantJump = false;
            ucmd->upmove = 0;
         }
         if ( p.z < -420.0f && st.phase != 0 )
            st.phase = 0;
         if ( st.phase != 1 )
            return;
      }
      else if ( st.phase != 1 )
      {
         int route = Bot21_PickRoute( pl );
         if ( route >= 0 )
         {
            st.phase = 1;
            st.route = route;
            st.started = level.time;
            st.viaDone = false;
            BOT21_LOG( "RadBots: V21 '%s' t %.1f jump route %d from %.0f %.0f %.0f\n",
                       bot->name, level.time, route, p.x, p.y, p.z );
         }
      }
   }

   if ( st.phase == 1 )
   {
      if ( pl->waterlevel >= 1 || p.z < -420.0f || level.time - st.started > 2.5f )
      {
         BOT21_LOG( "RadBots: V21 '%s' t %.1f jump failed at %.0f %.0f %.0f wl %d\n",
                    bot->name, level.time, p.x, p.y, p.z, pl->waterlevel );
         st.phase = 0;
      }
      else
      {
         qboolean landed = false;
         if ( ground && !onLift && pl->waterlevel == 0 && fabsf( p.z + 384.0f ) < 16.0f )
         {
            if ( st.route < 2 && p.x > -1970.0f && p.y < -310.0f ) landed = true;
            if ( st.route == 2 && p.x < -2260.0f ) landed = true;
         }
         if ( landed )
         {
            st.phase = 2;
            st.landed = level.time;
            BOT21_LOG( "RadBots: V21 '%s' t %.1f landed route %d at %.0f %.0f %.0f\n",
                       bot->name, level.time, st.route, p.x, p.y, p.z );
         }
         else
         {
            Vector target = Bot21_Landing( st.route );
            if ( st.route == 1 && p.y > -350.0f )
               target = Bot21_Landing( 0 );
            if ( st.route == 2 )
            {
               if ( !st.viaDone && Bot21_Clear( pl, p, target, 4.0f ) )
                  st.viaDone = true;
               if ( !st.viaDone )
               {
                  Vector via( -2160.0f, -60.0f, -384.0f );
                  if ( Bot21_Dist( p, via ) < 24.0f ) st.viaDone = true;
                  else target = via;
               }
            }
            Vector dir = target - p;
            dir.z = 0.0f;
            float d = dir.length();
            if ( d > 1.0f ) dir.normalize();
            Bot21_SetMove( bot, desiredFwd, desiredSide, dir, 400.0f );
            ucmd->upmove = 0;
            // Pulse jump if still on the lift; release it in the air.
            if ( onLift )
            {
               int tick = ( int )( ( level.time - st.started ) / ( float )FRAMETIME + 0.5f );
               wantJump = ( tick % 2 == 0 ) ? true : false;
            }
            else
               wantJump = false;
            return;
         }
      }
   }

   if ( st.phase == 2 )
   {
      Vector target;
      qboolean done = false;
      if ( st.route < 2 )
      {
         if ( p.y > -400.0f )
            target = Vector( -1888.0f, -409.0f, -384.0f );
         else if ( p.y > -500.0f )
            target = Vector( -1888.0f, -520.0f, -384.0f );
         else if ( p.x < -1740.0f )
            target = Vector( -1720.0f, -550.0f, -384.0f );
         else
            target = Vector( -1540.0f, -660.0f, -384.0f );
         done = ( p.x >= -1580.0f && p.y <= -610.0f ) ? true : false;
      }
      else
      {
         target = Vector( -2408.0f, -59.0f, -384.0f );
         done = Bot21_Dist( p, target ) < 28.0f ? true : false;
      }
      float d = Bot21_Dist( p, target );
      if ( pl->waterlevel >= 1 || p.z < -420.0f )
      {
         st.phase = 0;
      }
      else if ( done || level.time - st.landed > 3.5f )
      {
         Bot21_FinishEscape( bot, pl, st.route );
         st.phase = 3;
         st.landed = level.time;
         BOT21_LOG( "RadBots: V21 '%s' t %.1f inland at %.0f %.0f %.0f\n", bot->name, level.time, p.x, p.y, p.z );
      }
      else
      {
         Vector dir = target - p;
         dir.z = 0.0f;
         if ( d > 1.0f ) dir.normalize();
         Bot21_SetMove( bot, desiredFwd, desiredSide, dir, 400.0f );
         wantJump = false;
         ucmd->upmove = 0;
         return;
      }
   }

   if ( st.phase == 3 && ( level.time - st.landed > 8.0f || pl->waterlevel >= 2 ) )
      st.phase = 0;

   if ( onLadder || onLift || pl->waterlevel > 0 )
      return;

   qboolean upper = ( p.x > -1760.0f && p.x < -640.0f && p.y > 560.0f && p.y < 1440.0f &&
                      p.z > -48.0f && p.z < 160.0f ) ? true : false;
   qboolean lower = ( p.x > -2600.0f && p.x < -1640.0f && p.y > -600.0f && p.y < 200.0f &&
                      p.z > -396.0f && p.z < -300.0f ) ? true : false;
   if ( !upper && !lower )
      return;
   // If already over the water, let normal movement or water handling continue.
   if ( Bot21_WaterColumn( p, p.z, upper ) )
   {
      if ( !ground )
      {
         // Airborne over the pool: try to steer back to the nearest dry side.
         float bestD = 1e9f;
         Vector back = vec_zero;
         for ( int k = 0; k < 16; k++ )
         {
            float a = ( float )k * ( float )( 2.0 * M_PI / 16.0 );
            Vector dir( cosf( a ), sinf( a ), 0.0f );
            for ( float d = 16.0f; d <= 112.0f && d < bestD; d += 16.0f )
            {
               Vector q = p + dir * d;
               trace_t tr = G_Trace( q + Vector( 0, 0, 24 ), vec_zero, vec_zero, q - Vector( 0, 0, 80 ),
                                     ( Entity * )NULL, MASK_SOLID, "Bot21_AirBack" );
               if ( !tr.startsolid && tr.fraction < 1.0f &&
                    !( Bot21_Contents( Vector( q.x, q.y, tr.endpos[ 2 ] + 4.0f ) ) & CONTENTS_WATER ) )
               {
                  bestD = d;
                  back = dir;
                  break;
               }
            }
         }
         if ( bestD < 1e8f )
         {
            Bot21_SetMove( bot, desiredFwd, desiredSide, back, 400.0f );
            wantJump = false;
            ucmd->upmove = 0;
         }
      }
      return;
   }

   Vector f, r;
   bot->viewAngles.AngleVectors( &f, &r, NULL );
   f.z = 0.0f;
   r.z = 0.0f;
   if ( f.length() > 0.001f ) f.normalize();
   if ( r.length() > 0.001f ) r.normalize();
   Vector move = f * desiredFwd + r * desiredSide;
   float mag = move.length();
   Vector vel( pl->velocity.x, pl->velocity.y, 0.0f );
   float speed = vel.length();

   float look = ( wantJump || !ground ) ? 144.0f : 80.0f;
   if ( speed * 0.30f > look && ( wantJump || !ground ) )
      look = Bot_Clamp( speed * 0.30f, 144.0f, 192.0f );

   qboolean badMove = false;
   if ( mag > 20.0f )
   {
      Vector dir = move * ( 1.0f / mag );
      badMove = Bot21_PoolDirection( pl, dir, look, upper );
   }
   qboolean badVel = false;
   if ( speed > 100.0f )
   {
      Vector vd = vel * ( 1.0f / speed );
      float vdDist = Bot_Clamp( speed * ( ground ? 0.25f : 0.40f ), 32.0f, 160.0f );
      badVel = Bot21_PoolDirection( pl, vd, vdDist, upper );
   }

   if ( !badMove && !badVel )
      return;

   // If a bot returns to the lower pool edge, send it back inland instead of
   // letting it oscillate at the edge toward the same goal.
   if ( lower && ( badMove || badVel ) )
   {
      int route = -1;
      if ( p.x > -1970.0f && p.x < -1840.0f && p.y < -310.0f && p.y > -500.0f )
         route = 0;
      else if ( p.x < -2140.0f && p.y > -150.0f && p.y < 50.0f )
         route = 2;
      if ( route >= 0 )
      {
         qboolean fightingNearby = false;
         if ( bot->enemy )
         {
            Entity *en = bot->enemy;
            if ( en->deadflag == DEAD_NO && level.time - bot->lastEnemySeenTime < 1.0f &&
                 fabsf( en->worldorigin.z - p.z ) < 64.0f &&
                 Bot21_Dist( en->worldorigin, p ) < 350.0f &&
                 !Bot21_WaterColumn( en->worldorigin, p.z, false ) )
               fightingNearby = true;
         }
         if ( !fightingNearby )
         {
            st.phase = 2;
            st.route = route;
            st.landed = level.time;
            Vector target = route == 0 ?
               ( p.y > -400.0f ? Vector( -1888.0f, -409.0f, -384.0f ) : Vector( -1888.0f, -520.0f, -384.0f ) ) :
               Vector( -2408.0f, -59.0f, -384.0f );
            Vector dir = target - p;
            dir.z = 0.0f;
            if ( dir.length() > 1.0f ) dir.normalize();
            if ( !Bot21_PoolDirection( pl, dir, 48.0f, false ) )
            {
               Bot21_SetMove( bot, desiredFwd, desiredSide, dir, 400.0f );
               wantJump = false;
               ucmd->upmove = 0;
               BOT21_LOG( "RadBots: V21 '%s' t %.1f retreat route %d at %.0f %.0f %.0f\n",
                          bot->name, level.time, route, p.x, p.y, p.z );
               return;
            }
            st.phase = 0;
         }
      }
   }

   wantJump = false;
   ucmd->upmove = 0;

   if ( badVel )
   {
      Vector vd = vel * ( 1.0f / speed );
      // If the requested movement already goes away from the water, keep it unless it is unsafe.
      if ( mag > 20.0f && !badMove && ( move * vd ) < 0.0f )
         return;
      Vector brake = vd * -1.0f;
      if ( !Bot21_PoolDirection( pl, brake, 64.0f, upper ) )
      {
         Bot21_SetMove( bot, desiredFwd, desiredSide, brake, 400.0f );
         BOT21_LOG( "RadBots: V21 '%s' t %.1f brake %s at %.0f %.0f %.0f\n",
                    bot->name, level.time, upper ? "upper" : "lower", p.x, p.y, p.z );
         return;
      }
   }

   float base = mag > 20.0f ? ( float )atan2( move.y, move.x ) : ( float )atan2( -vel.y, -vel.x );
   static const float offs[] = { 0.52f, -0.52f, 1.05f, -1.05f, 1.57f, -1.57f, 2.09f, -2.09f, 2.62f, -2.62f, 3.14159f };
   for ( int k = 0; k < 11; k++ )
   {
      float a = base + offs[ k ];
      Vector cand( cosf( a ), sinf( a ), 0.0f );
      if ( Bot21_PoolDirection( pl, cand, look, upper ) )
         continue;
      if ( !Bot_IsDirectionSafe( pl, p, cand, 48.0f, 200.0f ) )
         continue;
      Vector waist = p + Vector( 0, 0, 22.0f );
      trace_t tr = G_Trace( waist, Vector( -10, -10, -8 ), Vector( 10, 10, 8 ), waist + cand * 48.0f,
                            pl, MASK_PLAYERSOLID, "Bot21_PoolAlt" );
      if ( tr.fraction <= 0.5f )
         continue;
      Bot21_SetMove( bot, desiredFwd, desiredSide, cand, mag > 400.0f ? 400.0f : ( mag > 20.0f ? mag : 300.0f ) );
      BOT21_LOG( "RadBots: V21 '%s' t %.1f avoid %s at %.0f %.0f %.0f\n",
                 bot->name, level.time, upper ? "upper" : "lower", p.x, p.y, p.z );
      return;
   }
   desiredFwd = 0.0f;
   desiredSide = 0.0f;
}


// v22: railroad edge safety and gap crossing; wos_river dry landings and bank routes.
struct Bot22State
{
   int   phase;
   int   route;
   int   pathLen;
   int   pathIdx;
   int   failedRoute;
   float started;
   float lastTime;
   float ledgeSince;
   float cooldown;
   float progressTime;
   float bestDist;
   float tx, ty, tz;
   float lx, ly;
   float drySince;
   short path[ 256 ];
};
static Bot22State s_bot22[ MAX_CLIENTS ];

static void Bot22_Reset( BotState *bot )
{
   int idx = ( int )( bot - s_bots );
   if ( idx >= 0 && idx < MAX_CLIENTS )
      memset( &s_bot22[ idx ], 0, sizeof( s_bot22[ idx ] ) );
}

static void Bot22_Move( BotState *bot, float &fwd, float &side, const Vector &p, const Vector &target, float speed )
{
   Vector d( target.x - p.x, target.y - p.y, 0.0f );
   float len = d.length();
   if ( len < 1.0f )
   {
      fwd = 0.0f;
      side = 0.0f;
      return;
   }
   d *= ( 1.0f / len );
   Bot21_SetMove( bot, fwd, side, d, speed );
}

static void Bot22_Face( BotState *bot, Player *pl, usercmd_t *ucmd, const Vector &dir, float pitch )
{
   if ( fabsf( dir.x ) + fabsf( dir.y ) < 0.001f ) return;
   Vector ang = Bot_VecToAngles( Vector( dir.x, dir.y, 0.0f ) );
   bot->viewAngles.y = Bot_ApproachAngle( bot->viewAngles.y, ang.y, 720.0f * ( float )FRAMETIME );
   bot->viewAngles.x = pitch;
   short d0 = pl->client ? pl->client->ps.pmove.delta_angles[ 0 ] : 0;
   short d1 = pl->client ? pl->client->ps.pmove.delta_angles[ 1 ] : 0;
   ucmd->angles[ 0 ] = ( short )( ANGLE2SHORT( bot->viewAngles.x ) - d0 );
   ucmd->angles[ 1 ] = ( short )( ANGLE2SHORT( bot->viewAngles.y ) - d1 );
}

static void Bot22_Finish( BotState *bot, Player *pl )
{
   Vector p = pl->worldorigin;
   Bot_ClearAllPaths( bot );
   bot->waterLadderLocked = false;
   bot->waterLadderUntil = 0.0f;
   bot->waterLadderStraight = false;
   bot->waterExitType = 0;
   bot->unstuckUntilTime = 0.0f;
   bot->stuckStreak = 0;
   bot->stuckCheckOrigin = p;
   bot->stuckCheckTime = level.time + 1.0f;
   bot->relocActive = false;
   bot->wallFollowUntil = 0.0f;
   bot->goalType = BOT_GOAL_NONE;
   bot->goalEntity = NULL;
   bot->nextGoalEvalTime = 0.0f;
   bot->regionAnchorPos = p;
   bot->regionAnchorTime = level.time;
}

static Bot22State *Bot22_Get( BotState *bot, Player *pl )
{
   int idx = ( int )( bot - s_bots );
   if ( idx < 0 || idx >= MAX_CLIENTS ) return NULL;
   Bot22State &st = s_bot22[ idx ];
   Vector p = pl->worldorigin;
   if ( level.time + 0.01f < st.lastTime ||
        ( st.lastTime > 0.0f && ( fabsf( p.x - st.lx ) > 400.0f || fabsf( p.y - st.ly ) > 400.0f ) ) )
      memset( &st, 0, sizeof( st ) );
   st.lastTime = level.time;
   st.lx = p.x;
   st.ly = p.y;
   return &st;
}

static qboolean Bot22_RailSupport( float x, float y, float z )
{
   float top = z + 24.0f;
   if ( top < 88.0f ) top = 88.0f;
   Vector a( x, y, top ), b( x, y, 24.0f );
   trace_t tr = G_Trace( a, vec_zero, vec_zero, b, ( Entity * )NULL, MASK_SOLID, "Bot22_RailSupport" );
   if ( tr.startsolid || tr.allsolid ) return true;
   return ( tr.fraction < 1.0f && tr.endpos[ 2 ] >= 32.0f ) ? true : false;
}

static qboolean Bot22_RailOuterBad( const Vector &p, float x, float y )
{
   qboolean outer = ( y > 864.0f || y < 412.0f || x < -3140.0f || x > 2350.0f ) ? true : false;
   if ( !outer ) return false;
   return !Bot22_RailSupport( x, y, p.z );
}

static qboolean Bot22_RailLandingSafe( float y )
{
   for ( float x = 1264.0f; x <= 1360.0f; x += 48.0f )
   {
      Vector a( x, y, 100.0f ), b( x, y, 24.0f );
      trace_t tr = G_Trace( a, vec_zero, vec_zero, b, ( Entity * )NULL, MASK_SOLID, "Bot22_RailLand" );
      if ( tr.startsolid || tr.fraction >= 1.0f || fabsf( tr.endpos[ 2 ] - 64.0f ) > 12.0f )
         return false;
      if ( Bot_IsHazardAt( Vector( x, y, tr.endpos[ 2 ] + 4.0f ) ) )
         return false;
   }
   return true;
}

static void Bot22_RailroadMove( BotState *bot, Player *pl, usercmd_t *ucmd,
                               float &desiredFwd, float &desiredSide, qboolean &wantJump, qboolean onLadder )
{
   Bot22State *sp = Bot22_Get( bot, pl );
   if ( !sp ) return;
   Bot22State &st = *sp;
   Vector p = pl->worldorigin;
   qboolean ground = pl->groundentity ? true : false;
   qboolean north = p.y >= 640.0f ? true : false;
   qboolean sideLedge = ( p.x >= 1424.0f && p.x < 2600.0f && p.z > 48.0f && p.z < 150.0f &&
                          ( p.y >= 780.0f || p.y <= 452.0f ) ) ? true : false;

   if ( st.phase == 0 )
   {
      if ( sideLedge )
      {
         if ( st.ledgeSince <= 0.0f ) st.ledgeSince = level.time;
      }
      else
         st.ledgeSince = 0.0f;

      float waited = st.ledgeSince > 0.0f ? level.time - st.ledgeSince : 0.0f;
      qboolean fighting = ( bot->enemy && bot->enemy->deadflag == DEAD_NO &&
                            level.time - bot->lastEnemySeenTime < 1.0f ) ? true : false;
      if ( sideLedge && level.time >= st.cooldown &&
           ( waited >= 2.5f && ( !fighting || waited >= 5.0f ) ) )
      {
         float lane = north ? 848.0f : 424.0f;
         if ( Bot22_RailLandingSafe( lane ) )
         {
            st.route = north ? 0 : 1;
            st.phase = ( p.x >= 1570.0f ) ? 2 : 1;
            st.started = level.time;
            BOT21_LOG( "RadBots: V22 '%s' t %.1f rail start route %d at %.0f %.0f %.0f\n",
                       bot->name, level.time, st.route, p.x, p.y, p.z );
         }
         else
            st.cooldown = level.time + 3.0f;
      }
   }

   if ( st.phase >= 1 && st.phase <= 4 )
   {
      float lane = st.route == 0 ? 848.0f : 424.0f;
      qboolean abort = false;
      if ( p.z < 40.0f || level.time - st.started > 9.0f ) abort = true;
      if ( abort )
      {
         BOT21_LOG( "RadBots: V22 '%s' t %.1f rail abort phase %d at %.0f %.0f %.0f\n",
                    bot->name, level.time, st.phase, p.x, p.y, p.z );
         st.phase = 0;
         st.ledgeSince = 0.0f;
         st.cooldown = level.time + 2.0f;
      }
      else
      {
         ucmd->upmove = 0;
         wantJump = false;
         if ( st.phase == 1 )
         {
            if ( p.x >= 1590.0f && ground )
               st.phase = 2;
            else
            {
               Vector target( 1610.0f, lane, 64.0f );
               // Near the tapered eastern end, first return to the lane center.
               Bot22_Move( bot, desiredFwd, desiredSide, p, target, 400.0f );
               return;
            }
         }
         if ( st.phase == 2 || st.phase == 3 )
         {
            if ( p.x <= 1368.0f && ground && p.z >= 56.0f )
            {
               st.phase = 4;
               BOT21_LOG( "RadBots: V22 '%s' t %.1f rail landed at %.0f %.0f %.0f\n",
                          bot->name, level.time, p.x, p.y, p.z );
            }
            else
            {
               if ( st.phase == 2 && ground && p.x < 1470.0f && p.x > 1420.0f && pl->velocity.x > -180.0f )
               {
                  // Not enough speed for the gap: back up and try again.
                  st.phase = 1;
                  Bot22_Move( bot, desiredFwd, desiredSide, p, Vector( 1610.0f, lane, 64.0f ), 400.0f );
                  return;
               }
               Vector dir( -1.0f, Bot_Clamp( ( lane - p.y ) / 64.0f, -0.6f, 0.6f ), 0.0f );
               dir.normalize();
               Bot21_SetMove( bot, desiredFwd, desiredSide, dir, 400.0f );
               if ( st.phase == 2 && ground && p.x <= 1496.0f )
               {
                  wantJump = true;
                  st.phase = 3;
                  st.progressTime = level.time;
                  BOT21_LOG( "RadBots: V22 '%s' t %.1f rail jump at %.0f %.0f %.0f v %.0f\n",
                             bot->name, level.time, p.x, p.y, p.z, pl->velocity.x );
               }
               else if ( st.phase == 3 && ground && p.x >= 1424.0f &&
                         level.time - st.progressTime >= 0.15f )
               {
                  // Jump did not carry the bot off the edge; jump again.
                  wantJump = true;
                  st.progressTime = level.time;
               }
               return;
            }
         }
         if ( st.phase == 4 )
         {
            float inland = st.route == 0 ? 736.0f : 528.0f;
            Vector target = p.x > 1290.0f ? Vector( 1280.0f, lane, 64.0f ) : Vector( 1240.0f, inland, 64.0f );
            if ( ( p.x <= 1300.0f && fabsf( p.y - inland ) < 36.0f ) ||
                 ( p.x < 1376.0f && p.y < 780.0f && p.y > 500.0f ) )
            {
               st.phase = 0;
               st.ledgeSince = 0.0f;
               st.cooldown = level.time + 3.0f;
               Bot22_Finish( bot, pl );
               BOT21_LOG( "RadBots: V22 '%s' t %.1f rail inland at %.0f %.0f %.0f\n",
                          bot->name, level.time, p.x, p.y, p.z );
            }
            else
            {
               Bot22_Move( bot, desiredFwd, desiredSide, p, target, 400.0f );
               return;
            }
         }
      }
   }

   // Outer-edge guard, including bots touching the ladder surfaces along the train sides.
   Vector f, r;
   bot->viewAngles.AngleVectors( &f, &r, NULL );
   f.z = 0.0f; r.z = 0.0f;
   if ( f.length() > 0.001f ) f.normalize();
   if ( r.length() > 0.001f ) r.normalize();
   Vector move = f * desiredFwd + r * desiredSide;
   float mag = move.length();
   Vector vel( pl->velocity.x, pl->velocity.y, 0.0f );

   float inward = p.y >= 640.0f ? -1.0f : 1.0f;
   qboolean currentBad = Bot22_RailOuterBad( p, p.x, p.y );

   if ( currentBad )
   {
      // Already beyond the outer edge: steer toward the nearest supported point.
      float best = 1e9f;
      Vector back( 0.0f, inward, 0.0f );
      for ( int k = 0; k < 16; k++ )
      {
         float a = ( float )k * ( float )( 2.0 * M_PI / 16.0 );
         Vector d( cosf( a ), sinf( a ), 0.0f );
         for ( float dist = 16.0f; dist <= 160.0f && dist < best; dist += 16.0f )
         {
            Vector q = p + d * dist;
            if ( q.y < 868.0f && q.y > 408.0f && Bot22_RailSupport( q.x, q.y, p.z ) )
            {
               best = dist;
               back = d;
               break;
            }
         }
      }
      Bot21_SetMove( bot, desiredFwd, desiredSide, back, 400.0f );
      wantJump = false;
      ucmd->upmove = 0;
      BOT21_LOG( "RadBots: V22 '%s' t %.1f rail recover at %.0f %.0f %.0f lad %d\n",
                 bot->name, level.time, p.x, p.y, p.z, onLadder ? 1 : 0 );
      return;
   }

   qboolean badMove = false;
   if ( mag > 20.0f )
   {
      Vector d = move * ( 1.0f / mag );
      float look = ( wantJump || !ground || onLadder ) ? 88.0f : 64.0f;
      for ( float dist = 16.0f; dist <= look; dist += 16.0f )
      {
         Vector q = p + d * dist;
         if ( Bot22_RailOuterBad( p, q.x, q.y ) )
         {
            badMove = true;
            break;
         }
      }
   }

   qboolean badVel = false;
   float speed = vel.length();
   if ( speed > 60.0f )
   {
      for ( int k = 1; k <= 3; k++ )
      {
         float t = 0.12f * ( float )k;
         if ( Bot22_RailOuterBad( p, p.x + vel.x * t, p.y + vel.y * t ) )
         {
            badVel = true;
            break;
         }
      }
   }

   // The outer ladder can lift and carry a bot over the side even when its input is small.
   qboolean edgeLadder = false;
   if ( onLadder && p.z < 180.0f )
   {
      float outward = -inward;
      if ( ( p.y > 850.0f || p.y < 426.0f ) &&
           Bot22_RailOuterBad( p, p.x, p.y + outward * 32.0f ) )
         edgeLadder = true;
   }

   if ( !badMove && !badVel && !edgeLadder )
      return;

   Vector corrected = move;
   if ( p.y > 780.0f || p.y < 496.0f )
   {
      float outward = -inward;
      if ( corrected.y * outward > 0.0f )
         corrected.y = 0.0f;

      float outVel = vel.y * outward;
      float edgeDist = 999.0f;
      for ( float dist = 8.0f; dist <= 96.0f; dist += 8.0f )
      {
         if ( Bot22_RailOuterBad( p, p.x, p.y + outward * dist ) )
         {
            edgeDist = dist;
            break;
         }
      }
      if ( edgeDist <= 32.0f || outVel > 80.0f || edgeLadder )
         corrected.y = inward * ( ( edgeDist <= 20.0f || outVel > 150.0f ) ? 400.0f : 220.0f );
      else if ( badMove )
         corrected.y = inward * 100.0f;
   }

   // Ends of the train: reverse longitudinal movement if it leads off the end.
   if ( p.x < -3080.0f || p.x > 2300.0f )
   {
      float cm = corrected.length();
      if ( cm > 20.0f )
      {
         Vector d = corrected * ( 1.0f / cm );
         for ( float dist = 16.0f; dist <= 64.0f; dist += 16.0f )
         {
            Vector q = p + d * dist;
            if ( Bot22_RailOuterBad( p, q.x, q.y ) )
            {
               corrected.x = p.x < 0.0f ? 300.0f : -300.0f;
               break;
            }
         }
      }
      if ( badVel && ( ( p.x < -3080.0f && vel.x < 0.0f ) || ( p.x > 2300.0f && vel.x > 0.0f ) ) )
         corrected.x = p.x < 0.0f ? 300.0f : -300.0f;
   }

   float cm = corrected.length();
   if ( cm > 400.0f )
      corrected *= ( 400.0f / cm );
   desiredFwd = corrected * f;
   desiredSide = corrected * r;
   wantJump = false;
   if ( onLadder || badMove || badVel )
      ucmd->upmove = 0;
   if ( badMove || badVel )
      BOT21_LOG( "RadBots: V22 '%s' t %.1f rail guard at %.0f %.0f %.0f lad %d\n",
                 bot->name, level.time, p.x, p.y, p.z, onLadder ? 1 : 0 );
}

// River navigation grid.
#define B22_NX 138
#define B22_NY 41
#define B22_N ( B22_NX * B22_NY )

struct Bot22Exit
{
   float ax, ay; // approach through water
   float bx, by; // first dry bank
   float ix, iy; // inland
};
static const Bot22Exit s_bot22Exits[] =
{
   { -2040, -256, -2040, -144, -2040,  -64 },
   { -1912, -256, -1912, -144, -1912,  -80 },
   { -1760, -544, -1680, -544, -1600, -544 },
   { -1920, -704, -1856, -704, -1792, -704 },
   { -1760, -160, -1680, -160, -1624, -160 },
   { -1272,  -96, -1272,  -16, -1272,   64 },
   { -1432, -256, -1360, -256, -1296, -256 },
   { -1504,  -32, -1600,   32, -1664,   64 },
   {  -504, -160,  -416, -160,  -352, -160 },
   {  -344, -352,  -344, -280,  -344, -208 },
   {   832,    0,   752,    0,   704,   32 },
   {   784,  -48,   720,  -32,   688,   -8 }
};
static const int B22_EXITS = sizeof( s_bot22Exits ) / sizeof( s_bot22Exits[ 0 ] );

static unsigned char s_bot22Grid[ B22_N ];
static qboolean s_bot22GridReady = false;
static float s_bot22GridTime = 0.0f;

static Vector Bot22_CellPos( int c )
{
   return Vector( -2240.0f + 32.0f * ( float )( c % B22_NX ),
                  -832.0f + 32.0f * ( float )( c / B22_NX ), 100.0f );
}

static int Bot22_Cell( float x, float y )
{
   int i = ( int )floorf( ( x + 2240.0f ) / 32.0f + 0.5f );
   int j = ( int )floorf( ( y + 832.0f ) / 32.0f + 0.5f );
   if ( i < 0 || j < 0 || i >= B22_NX || j >= B22_NY ) return -1;
   return j * B22_NX + i;
}

static void Bot22_BuildGrid( void )
{
   if ( s_bot22GridReady && level.time + 0.01f >= s_bot22GridTime )
   {
      s_bot22GridTime = level.time;
      return;
   }
   s_bot22GridReady = true;
   s_bot22GridTime = level.time;
   int count = 0;
   for ( int c = 0; c < B22_N; c++ )
   {
      Vector q = Bot22_CellPos( c );
      s_bot22Grid[ c ] = 0;
      Vector a( q.x, q.y, 170.0f ), b( q.x, q.y, -16.0f );
      trace_t tr = G_Trace( a, vec_zero, vec_zero, b, ( Entity * )NULL, MASK_SOLID, "Bot22_Grid" );
      if ( tr.startsolid || tr.allsolid ) continue;
      float floorZ = tr.endpos[ 2 ];
      if ( floorZ < 122.0f &&
           ( Bot21_Contents( Vector( q.x, q.y, 122.0f ) ) & CONTENTS_WATER ) )
      {
         // Keep a little clearance from vertical banks.
         qboolean clear = true;
         static const float ox[ 4 ] = { 10, -10, 0, 0 };
         static const float oy[ 4 ] = { 0, 0, 10, -10 };
         for ( int k = 0; k < 4; k++ )
            if ( Bot21_Contents( Vector( q.x + ox[ k ], q.y + oy[ k ], 150.0f ) ) & CONTENTS_SOLID )
               clear = false;
         if ( clear )
         {
            s_bot22Grid[ c ] = 1;
            count++;
         }
      }
   }
   BOT21_LOG( "RadBots: V22 river grid %d water cells\n", count );
}

static int Bot22_NearestWaterCell( float x, float y )
{
   int c = Bot22_Cell( x, y );
   if ( c >= 0 && s_bot22Grid[ c ] ) return c;
   int best = -1;
   float bd = 1e9f;
   for ( int dx = -3; dx <= 3; dx++ )
      for ( int dy = -3; dy <= 3; dy++ )
      {
         int n = Bot22_Cell( x + dx * 32.0f, y + dy * 32.0f );
         if ( n < 0 || !s_bot22Grid[ n ] ) continue;
         Vector q = Bot22_CellPos( n );
         float d = ( q.x - x ) * ( q.x - x ) + ( q.y - y ) * ( q.y - y );
         if ( d < bd ) { bd = d; best = n; }
      }
   return best;
}

static qboolean Bot22_SwimClear( const Vector &a, const Vector &b )
{
   float d = Bot21_Dist( a, b );
   int n = ( int )( d / 16.0f ) + 1;
   for ( int k = 1; k <= n; k++ )
   {
      float t = ( float )k / ( float )n;
      float x = a.x + ( b.x - a.x ) * t;
      float y = a.y + ( b.y - a.y ) * t;
      int c = Bot22_Cell( x, y );
      if ( c < 0 || !s_bot22Grid[ c ] ) return false;
   }
   trace_t tr = G_Trace( Vector( a.x, a.y, 140.0f ), Vector( -10, -10, -8 ), Vector( 10, 10, 8 ),
                         Vector( b.x, b.y, 140.0f ), ( Entity * )NULL, MASK_SOLID, "Bot22_SwimClear" );
   return ( !tr.startsolid && tr.fraction >= 0.99f ) ? true : false;
}

static qboolean Bot22_SelectRiverRoute( BotState *bot, Player *pl, Bot22State &st, int avoid )
{
   Bot22_BuildGrid();
   Vector p = pl->worldorigin;
   int start = Bot22_NearestWaterCell( p.x, p.y );
   if ( start < 0 ) return false;

   static short prev[ B22_N ];
   static short queue[ B22_N ];
   static short dist[ B22_N ];
   for ( int c = 0; c < B22_N; c++ ) prev[ c ] = -2;
   int head = 0, tail = 0;
   queue[ tail++ ] = ( short )start;
   prev[ start ] = -1;
   dist[ start ] = 0;
   static const int dx[ 8 ] = { 1, -1, 0, 0, 1, 1, -1, -1 };
   static const int dy[ 8 ] = { 0, 0, 1, -1, 1, -1, 1, -1 };
   while ( head < tail )
   {
      int c = queue[ head++ ];
      int x = c % B22_NX, y = c / B22_NX;
      for ( int k = 0; k < 8; k++ )
      {
         int nx = x + dx[ k ], ny = y + dy[ k ];
         if ( nx < 0 || ny < 0 || nx >= B22_NX || ny >= B22_NY ) continue;
         int n = ny * B22_NX + nx;
         if ( prev[ n ] != -2 || !s_bot22Grid[ n ] ) continue;
         if ( k >= 4 && ( !s_bot22Grid[ y * B22_NX + nx ] || !s_bot22Grid[ ny * B22_NX + x ] ) )
            continue;
         prev[ n ] = ( short )c;
         dist[ n ] = ( short )( dist[ c ] + 1 );
         queue[ tail++ ] = ( short )n;
      }
   }

   int best = -1, bestCell = -1;
   float bestScore = 1e9f;
   for ( int e = 0; e < B22_EXITS; e++ )
   {
      if ( e == avoid ) continue;
      const Bot22Exit &ex = s_bot22Exits[ e ];
      int c = Bot22_NearestWaterCell( ex.ax, ex.ay );
      if ( c < 0 || prev[ c ] == -2 ) continue;
      float score = ( float )dist[ c ] * 32.0f;
      // Prefer a straight approach when distances are similar.
      score += 0.15f * Bot21_Dist( p, Vector( ex.ax, ex.ay, p.z ) );
      // Eastern bank is higher; use it first from the eastern pool, but prefer
      // gentle banks if a bot elsewhere is similarly close to one.
      if ( e >= 10 && p.x < 700.0f ) score += 300.0f;
      if ( score < bestScore )
      {
         bestScore = score;
         best = e;
         bestCell = c;
      }
   }
   if ( best < 0 ) return false;

   short rev[ B22_N ];
   int len = 0;
   for ( int c = bestCell; c >= 0 && len < B22_N; c = prev[ c ] )
      rev[ len++ ] = ( short )c;
   if ( len > 256 ) return false;
   st.pathLen = len;
   for ( int i = 0; i < len; i++ )
      st.path[ i ] = rev[ len - 1 - i ];
   st.pathIdx = 0;
   st.route = best;
   st.phase = 2;
   st.started = level.time;
   st.progressTime = level.time;
   st.bestDist = ( float )len;
   st.drySince = 0.0f;
   BOT21_LOG( "RadBots: V22 '%s' t %.1f river route %d len %d from %.0f %.0f %.0f\n",
              bot->name, level.time, best, len, p.x, p.y, p.z );
   return true;
}

// 0 = no floor, 1 = dry, 2 = water
static int Bot22_RiverColumn( float x, float y, float z, float *landZ )
{
   Vector a( x, y, z + 8.0f ), b( x, y, -32.0f );
   if ( Bot21_Contents( a ) & CONTENTS_SOLID ) return 0;
   trace_t tr = G_Trace( a, vec_zero, vec_zero, b, ( Entity * )NULL, MASK_SOLID, "Bot22_RiverColumn" );
   float end = tr.fraction < 1.0f ? tr.endpos[ 2 ] : -32.0f;
   if ( landZ ) *landZ = end;
   if ( Bot21_Contents( Vector( x, y, end + 4.0f ) ) & CONTENTS_WATER )
      return 2;
   if ( tr.fraction >= 1.0f ) return 0;
   if ( Bot_IsHazardAt( Vector( x, y, end + 4.0f ) ) ) return 0;
   return 1;
}

static qboolean Bot22_RiverDry( float x, float y, float z, float *landZ )
{
   float h = 0.0f;
   if ( Bot22_RiverColumn( x, y, z, &h ) != 1 ) return false;
   static const float ox[ 4 ] = { 16, -16, 0, 0 };
   static const float oy[ 4 ] = { 0, 0, 16, -16 };
   for ( int k = 0; k < 4; k++ )
   {
      float h2 = 0.0f;
      int c = Bot22_RiverColumn( x + ox[ k ], y + oy[ k ], z, &h2 );
      if ( c != 1 || fabsf( h2 - h ) > 64.0f ) return false;
   }
   if ( landZ ) *landZ = h;
   return true;
}

static qboolean Bot22_FindAirLanding( Player *pl, Bot22State &st )
{
   Vector p = pl->worldorigin;
   float best = 1e9f;
   qboolean found = false;

   // Known dry landings for the three spawns above the river.
   static const float spawn[ 3 ][ 4 ] =
   {
      { -2020, -450, -2120, -450 },
      {  1547,  -23,  1547, -240 },
      {     0, -464,     0, -704 }
   };
   for ( int s = 0; s < 3; s++ )
   {
      if ( Bot21_Dist( p, Vector( spawn[ s ][ 0 ], spawn[ s ][ 1 ], p.z ) ) < 100.0f && p.z > 700.0f )
      {
         float h;
         if ( Bot22_RiverDry( spawn[ s ][ 2 ], spawn[ s ][ 3 ], p.z, &h ) )
         {
            st.tx = spawn[ s ][ 2 ];
            st.ty = spawn[ s ][ 3 ];
            st.tz = h;
            return true;
         }
      }
   }

   for ( int ring = 1; ring <= 10; ring++ )
   {
      float d = ( float )ring * 40.0f;
      for ( int k = 0; k < 16; k++ )
      {
         float a = ( float )k * ( float )( 2.0 * M_PI / 16.0 );
         Vector q( p.x + cosf( a ) * d, p.y + sinf( a ) * d, p.z );
         float h;
         if ( !Bot22_RiverDry( q.x, q.y, p.z, &h ) ) continue;
         if ( h > p.z + 8.0f ) continue;

         // Estimate whether the remaining fall time is sufficient.
         float drop = p.z - h;
         float vz = pl->velocity.z;
         float disc = vz * vz + 1600.0f * ( drop > 0.0f ? drop : 0.0f );
         float t = ( vz + sqrtf( disc ) ) / 800.0f;
         if ( t < 0.1f ) t = 0.1f;
         if ( d > 280.0f * t + 24.0f ) continue;

         trace_t tr = G_Trace( p + Vector( 0, 0, 24 ), Vector( -8, -8, -8 ), Vector( 8, 8, 8 ),
                               Vector( q.x, q.y, p.z + 24.0f ), pl, MASK_SOLID, "Bot22_AirClear" );
         if ( tr.startsolid || tr.fraction < 0.99f ) continue;
         float score = d + ( p.z - h ) * 0.05f;
         if ( score < best )
         {
            best = score;
            st.tx = q.x; st.ty = q.y; st.tz = h;
            found = true;
         }
      }
      if ( found ) return true;
   }
   return found;
}

static void Bot22_RiverMove( BotState *bot, Player *pl, usercmd_t *ucmd,
                            float &desiredFwd, float &desiredSide, qboolean &wantJump, qboolean onLadder )
{
   Bot22State *sp = Bot22_Get( bot, pl );
   if ( !sp ) return;
   Bot22State &st = *sp;
   Vector p = pl->worldorigin;
   qboolean ground = pl->groundentity ? true : false;
   int actualWater = 0;
   if ( p.z < 200.0f )
   {
      if ( Bot21_Contents( p + Vector( 0, 0, 4 ) ) & CONTENTS_WATER ) actualWater = 1;
      if ( Bot21_Contents( p + Vector( 0, 0, 32 ) ) & CONTENTS_WATER ) actualWater = 2;
   }

   // Swimming: commit to a route and keep it until the bot is inland.
   if ( st.phase != 2 && st.phase != 3 && actualWater >= 2 )
   {
      if ( !Bot22_SelectRiverRoute( bot, pl, st, -1 ) )
      {
         st.phase = 0;
         return;
      }
   }

   if ( st.phase == 2 || st.phase == 3 )
   {
      const Bot22Exit &ex = s_bot22Exits[ st.route ];
      Vector approach( ex.ax, ex.ay, 100.0f );
      Vector bank( ex.bx, ex.by, 140.0f );
      Vector inland( ex.ix, ex.iy, 160.0f );

      if ( st.phase == 2 )
      {
         if ( actualWater == 0 && p.z > 124.0f )
         {
            st.phase = 3;
            st.started = level.time;
            BOT21_LOG( "RadBots: V22 '%s' t %.1f river out route %d at %.0f %.0f %.0f\n",
                       bot->name, level.time, st.route, p.x, p.y, p.z );
         }
         else
         {
            // Advance along the stored path.
            int last = st.pathLen - 1;
            int bestIdx = st.pathIdx;
            float bestD = 1e9f;
            for ( int i = st.pathIdx; i < st.pathLen && i <= st.pathIdx + 8; i++ )
            {
               float d = Bot21_Dist( p, Bot22_CellPos( st.path[ i ] ) );
               if ( d < bestD ) { bestD = d; bestIdx = i; }
            }
            st.pathIdx = bestIdx;

            float remaining = ( float )( last - st.pathIdx ) + bestD / 64.0f;
            if ( remaining < st.bestDist - 0.75f )
            {
               st.bestDist = remaining;
               st.progressTime = level.time;
            }

            qboolean nearExit = Bot21_Dist( p, approach ) < 56.0f || st.pathIdx >= last;
            if ( nearExit )
            {
               // Give the final climb its own progress allowance.
               float db = Bot21_Dist( p, bank );
               if ( db < st.bestDist * 0.0f + 1000.0f && st.drySince == 0.0f )
               {
                  st.drySince = level.time;
               }
            }

            qboolean failed = false;
            if ( !nearExit && level.time - st.progressTime > 3.0f ) failed = true;
            if ( nearExit && st.drySince > 0.0f && level.time - st.drySince > 3.5f ) failed = true;
            if ( level.time - st.started > 20.0f ) failed = true;
            if ( failed )
            {
               int old = st.route;
               BOT21_LOG( "RadBots: V22 '%s' t %.1f river reroute from %d at %.0f %.0f %.0f\n",
                          bot->name, level.time, old, p.x, p.y, p.z );
               if ( !Bot22_SelectRiverRoute( bot, pl, st, old ) )
               {
                  st.phase = 0;
                  return;
               }
               return;
            }

            Vector target = approach;
            if ( !nearExit )
            {
               int pick = st.pathIdx;
               for ( int i = st.pathIdx + 1; i < st.pathLen && i <= st.pathIdx + 12; i++ )
               {
                  if ( Bot22_SwimClear( p, Bot22_CellPos( st.path[ i ] ) ) )
                     pick = i;
                  else if ( i > st.pathIdx + 2 )
                     break;
               }
               target = Bot22_CellPos( st.path[ pick ] );
               if ( pick >= last || Bot22_SwimClear( p, approach ) && Bot21_Dist( p, approach ) < 160.0f )
                  target = approach;
            }
            else
               target = inland;

            Vector dir( target.x - p.x, target.y - p.y, 0.0f );
            if ( dir.length() > 0.1f ) dir.normalize();

            qboolean visible = ( bot->enemy && bot->enemy->deadflag == DEAD_NO &&
                                 level.time - bot->lastEnemySeenTime < 0.5f ) ? true : false;
            if ( nearExit || !visible )
               Bot22_Face( bot, pl, ucmd, dir, nearExit ? -25.0f : -12.0f );
            Bot21_SetMove( bot, desiredFwd, desiredSide, dir, 400.0f );

            int tick = ( int )( level.time / ( float )FRAMETIME + 0.5f );
            wantJump = false;
            ucmd->upmove = 200;
            if ( nearExit )
            {
               // Pulse upward input to allow a water jump onto the bank.
               if ( tick % 4 == 0 )
               {
                  ucmd->upmove = 0;
               }
               else if ( tick % 4 == 1 )
               {
                  wantJump = true;
                  ucmd->upmove = 200;
               }
            }
            bot->unstuckUntilTime = 0.0f;
            return;
         }
      }
   }

   if ( st.phase == 3 )
   {
      const Bot22Exit &ex = s_bot22Exits[ st.route ];
      Vector inland( ex.ix, ex.iy, 160.0f );
      if ( actualWater >= 2 && level.time - st.started > 0.3f )
      {
         // Fell back in: resume the same committed route.
         int old = st.route;
         if ( Bot22_SelectRiverRoute( bot, pl, st, -1 ) )
         {
            ( void )old;
         }
         else st.phase = 0;
         return;
      }
      if ( ( ground && actualWater == 0 && Bot21_Dist( p, inland ) < 32.0f ) ||
           level.time - st.started > 2.5f )
      {
         st.phase = 0;
         st.cooldown = level.time + 1.0f;
         Bot22_Finish( bot, pl );
         BOT21_LOG( "RadBots: V22 '%s' t %.1f river inland at %.0f %.0f %.0f\n",
                    bot->name, level.time, p.x, p.y, p.z );
         return;
      }
      Bot22_Move( bot, desiredFwd, desiredSide, p, inland, 400.0f );
      wantJump = false;
      ucmd->upmove = actualWater > 0 ? 200 : 0;
      return;
   }

   // Airborne over the river: steer to dry ground before reaching the water.
   if ( ground || onLadder || actualWater > 0 || p.z < 132.0f )
   {
      if ( st.phase == 1 )
      {
         BOT21_LOG( "RadBots: V22 '%s' t %.1f river air end at %.0f %.0f %.0f ground %d water %d\n",
                    bot->name, level.time, p.x, p.y, p.z, ground ? 1 : 0, actualWater );
         st.phase = 0;
         if ( ground && actualWater == 0 )
            Bot22_Finish( bot, pl );
      }
      return;
   }

   if ( st.phase == 0 )
   {
      // Only take control for high falls, including the initial spawn frame.
      if ( p.z < 220.0f ) return;
      if ( pl->velocity.z > 80.0f ) return;
      float h;
      if ( Bot22_RiverColumn( p.x, p.y, p.z, &h ) != 2 ) return;
      if ( Bot22_FindAirLanding( pl, st ) )
      {
         st.phase = 1;
         st.started = level.time;
         BOT21_LOG( "RadBots: V22 '%s' t %.1f river air target %.0f %.0f %.0f from %.0f %.0f %.0f\n",
                    bot->name, level.time, st.tx, st.ty, st.tz, p.x, p.y, p.z );
      }
      else
         return;
   }

   if ( st.phase == 1 )
   {
      if ( p.z < st.tz - 16.0f )
      {
         // Missed the upper ledge; look for another dry landing below.
         if ( !Bot22_FindAirLanding( pl, st ) )
         {
            st.phase = 0;
            return;
         }
      }
      Vector target( st.tx, st.ty, st.tz );
      float d = Bot21_Dist( p, target );
      Vector vel( pl->velocity.x, pl->velocity.y, 0.0f );
      Vector predicted = p + vel * 0.20f;
      Vector dir( target.x - predicted.x, target.y - predicted.y, 0.0f );
      float pd = dir.length();
      if ( pd > 1.0f )
      {
         dir.normalize();
         float speed = pd < 40.0f ? Bot_Clamp( pd * 10.0f, 80.0f, 400.0f ) : 400.0f;
         Bot21_SetMove( bot, desiredFwd, desiredSide, dir, speed );
      }
      else
      {
         desiredFwd = 0.0f;
         desiredSide = 0.0f;
      }
      ( void )d;
      wantJump = false;
      ucmd->upmove = 0;
   }
}

static void Bot_BuildUserCmd( BotState *bot, Player *pl, usercmd_t *ucmd )
{
   memset( ucmd, 0, sizeof( usercmd_t ) );
   ucmd->msec = ( byte )( FRAMETIME * 1000.0f );
   ucmd->lightlevel = 128;

   // Never trigger scoreboard unicasts for bots
   if ( pl->client )
   {
      pl->client->showinfo = false;
      pl->client->ping = 0;
   }

   // Intermission: stay quiet unless no humans are on the server after 15s
   if ( level.intermissiontime )
   {
      if ( level.time > level.intermissiontime + 15.0f )
      {
         qboolean humanPresent = false;
         for ( int i = 0; i < game.maxclients; i++ )
         {
            edict_t *ed = &g_edicts[ i + 1 ];
            if ( ed->inuse && !Bot_IsBot( ed ) )
            {
               humanPresent = true;
               break;
            }
         }
         if ( !humanPresent )
         {
            bot->respawnPulse = !bot->respawnPulse;
            if ( bot->respawnPulse )
               ucmd->buttons = BUTTON_ATTACK | BUTTON_ANY;
         }
      }
      return;
   }

   // Dead: wait briefly then pulse attack to trigger EV_Player_Respawn
   if ( pl->deadflag != DEAD_NO )
   {
      Bot21_Reset( bot );
      if ( bot->deathTime <= 0.0f )
         bot->deathTime = level.time;

      if ( level.time > bot->deathTime + 1.2f && level.time > pl->respawn_time )
      {
         bot->respawnPulse = !bot->respawnPulse;
         if ( bot->respawnPulse )
            ucmd->buttons = BUTTON_ATTACK;
      }

      bot->enemy = NULL;
      bot->goalType = BOT_GOAL_NONE;
      Bot_ClearAllPaths( bot );
      return;
   }

   // Just respawned? Reset transient state
   if ( bot->deathTime > 0.0f )
   {
      bot->deathTime = 0.0f;
      bot->respawnPulse = false;
      bot->viewAngles = pl->angles;
      bot->stuckCheckOrigin = pl->worldorigin;
      bot->stuckCheckTime = level.time + 0.8f;
      bot->regionAnchorPos = pl->worldorigin;
      bot->regionAnchorTime = level.time;
      bot->waterLadderLocked = false;
      bot->waterLadderUntil = 0.0f;
      bot->waterLadderStraight = false;
      bot->waterExitType = 0;
      bot->waterAvoidUntil = 0.0f;
      bot->relocActive = false;
      bot->relocPrevDir = vec_zero;
      bot->lastHealth = pl->health;
   }

   float skill = Bot_GetEffectiveSkill( bot );
   float skillFrac = skill / 10.0f; // 0.0 .. 1.0

   // Detect taking damage -> turn faster / retaliate
   if ( pl->health < bot->lastHealth )
   {
      s_lastCombatPos = pl->worldorigin;
      s_lastCombatTime = level.time;
   }
   if ( pl->health < bot->lastHealth && pl->enemy && pl->enemy->isSubclassOf( Player ) )
   {
      Player *attacker = ( Player * )( ( Entity * )pl->enemy );
      if ( attacker != pl && attacker->deadflag == DEAD_NO && !OnSameTeam( pl, attacker ) )
      {
         if ( ( Entity * )bot->enemy != ( Entity * )attacker || ( level.time - bot->lastEnemySeenTime ) > 1.0f )
            bot->enemyFirstSeenTime = level.time;
         bot->enemy = attacker;
         bot->lastEnemyPos = attacker->worldorigin;
         bot->lastEnemySeenTime = level.time;

         // React to being shot: dodge sideways (and sometimes hop)
         bot->hurtReactUntilTime = level.time + 0.5f + Bot_Rand01() * 0.4f;
         bot->hurtStrafeDir = ( Bot_Rand01() < 0.5f ) ? -1 : 1;
         bot->strafeDir = bot->hurtStrafeDir;

         // Sometimes retreat when hurt and already low, more likely for cautious bots
         if ( level.time >= bot->nextRetreatRollTime && pl->health < 60.0f )
         {
            bot->nextRetreatRollTime = level.time + 3.0f;
            float retreatChance = 0.35f;
            if ( bot->personality == BOT_PERS_CAUTIOUS ) retreatChance = 0.6f;
            else if ( bot->personality == BOT_PERS_AGGRESSIVE ) retreatChance = 0.12f;
            retreatChance *= ( 1.15f - 0.5f * skillFrac_early( bot ) );
            if ( pl->health < 30.0f ) retreatChance += 0.15f;
            if ( Bot_Rand01() < retreatChance )
            {
               bot->retreatUntilTime = level.time + 2.5f + Bot_Rand01() * 2.0f;
               bot->nextGoalEvalTime = 0.0f;
            }
         }
      }
   }
   bot->lastHealth = pl->health;

   // 1. Target acquisition
   Player *visibleEnemy = Bot_FindBestEnemy( bot, pl );
   if ( visibleEnemy )
   {
      if ( ( Entity * )bot->enemy != ( Entity * )visibleEnemy )
         bot->enemyFirstSeenTime = level.time;
      bot->enemy = visibleEnemy;
      bot->lastEnemyPos = visibleEnemy->worldorigin;
      bot->lastEnemySeenTime = level.time;
   }
   else if ( bot->enemy )
   {
      Entity *e = bot->enemy;
      float forgetTime = ( bot->personality == BOT_PERS_AGGRESSIVE ) ? 8.0f : ( ( bot->personality == BOT_PERS_CAUTIOUS ) ? 4.0f : 5.5f );
      if ( !e->edict || !e->edict->inuse || e->deadflag != DEAD_NO || ( level.time - bot->lastEnemySeenTime ) > forgetTime )
         bot->enemy = NULL;
   }

   // 2. Weapon selection
   float enemyDist = visibleEnemy ? ( visibleEnemy->worldorigin - pl->worldorigin ).length() : 450.0f;
   Bot_SelectBestWeapon( bot, pl, enemyDist );

   // 3. Goal & path planning
   Bot_ChooseGoal( bot, pl, visibleEnemy );
   if ( level.time >= bot->nextPathPlanTime && bot->goalType != BOT_GOAL_NONE )
   {
      qboolean havePath = ( bot->nativePath != NULL ) || ( bot->wpPathLen > 0 && bot->wpPathIdx < bot->wpPathLen );
      Vector toGoal = bot->goalPos - pl->worldorigin;
      float goalDist = toGoal.length();
      if ( !havePath && goalDist > 72.0f && !Bot_IsWalkableLink( pl->worldorigin, bot->goalPos ) )
      {
         // Old check only planned when the goal was over 256 units away and out of
         // sight, so bots walked straight into walls and corners toward nearby goals.
         Bot_PlanPathTo( bot, pl, bot->goalPos );
      }
      else if ( !havePath )
      {
         bot->nextPathPlanTime = level.time + 0.5f;
      }
   }

   // 4. Determine movement target & desired look angles
   Vector moveTarget = Bot_GetNextMoveTarget( bot, pl );
   Vector moveDir = moveTarget - pl->worldorigin;
   moveDir.z = 0.0f;
   float moveDist = moveDir.length();
   if ( moveDist > 1.0f )
      moveDir *= ( 1.0f / moveDist );
   else
      moveDir = Vector( 1, 0, 0 );

   // Desired aim angles
   Vector desiredAngles = bot->viewAngles;
   qboolean wantFire = false;

   if ( visibleEnemy )
   {
      Weapon *curWeap = pl->CurrentWeapon();
      Vector muzzle = pl->GunPosition();
      Vector aimPos = visibleEnemy->worldorigin + Vector( 0, 0, visibleEnemy->viewheight * ( 0.65f + 0.25f * skillFrac ) );

      // Aim at feet for splash weapons when enemy is on ground at safe distance
      if ( curWeap && Bot_IsSplashWeapon( curWeap ) && visibleEnemy->groundentity && enemyDist > 260.0f )
      {
         aimPos = visibleEnemy->worldorigin + Vector( 0, 0, 8.0f );
      }

      // Projectile lead using SiN's G_PredictPosition, blended by skill
      if ( curWeap )
      {
         float projSpeed = curWeap->GetProjectileSpeed();
         if ( projSpeed > 50.0f )
         {
            Vector predicted = G_PredictPosition( muzzle, aimPos, visibleEnemy->velocity, projSpeed );
            float leadBlend = 0.10f + 0.90f * skillFrac;
            aimPos = aimPos + ( predicted - aimPos ) * leadBlend;
         }
      }

      // Update drifting skill-based aim error
      if ( level.time >= bot->nextAimErrorTime )
      {
         // Eased low end: ~17 deg at skill 0, ~12.6 at skill 2, ~8.8 at skill 4, ~0.8 at skill 10
         float maxErr = powf( 1.0f - skillFrac, 1.35f ) * 16.0f + 0.8f;
         bot->aimError.x = Bot_CRand() * maxErr * 0.65f + bot->aimBiasPitch * maxErr * 0.35f;
         bot->aimError.y = Bot_CRand() * maxErr + bot->aimBiasYaw * maxErr * 0.45f;
         bot->aimError.z = 0.0f;
         bot->nextAimErrorTime = level.time + 0.25f + ( 1.0f - skillFrac ) * 0.35f;
      }

      // Occasional deliberate whiff: aim drifts well off target for a moment
      if ( level.time >= bot->nextMissRollTime )
      {
         bot->nextMissRollTime = level.time + 1.2f + Bot_Rand01() * 1.5f;
         float missChance = 0.62f * ( 1.0f - skillFrac ) * ( 1.0f - skillFrac ) + 0.03f;
         if ( Bot_Rand01() < missChance )
            bot->missUntilTime = level.time + 0.3f + Bot_Rand01() * 0.4f;
      }
      float whiffYaw = 0.0f, whiffPitch = 0.0f;
      if ( level.time < bot->missUntilTime )
      {
         float side = ( bot->aimBiasYaw >= 0.0f ) ? 1.0f : -1.0f;
         whiffYaw = side * ( 7.0f + 8.0f * ( 1.0f - skillFrac ) );
         whiffPitch = bot->aimBiasPitch * 4.0f;
      }

      desiredAngles = Bot_VecToAngles( aimPos - muzzle );
      desiredAngles.x = Bot_Clamp( desiredAngles.x + bot->aimError.x + whiffPitch, -80.0f, 80.0f );
      desiredAngles.y = Bot_AngleNormalize180( desiredAngles.y + bot->aimError.y + whiffYaw );

      // Reaction delay + aim alignment + splash safety check before firing
      // ~1.2 s at skill 0, ~0.8 s at skill 2, ~0.5 s at skill 4, ~0.12 s at skill 10
      float reactionDelay = ( 1.0f - skillFrac ) * ( 1.0f - skillFrac ) * 1.05f + 0.12f;
      if ( bot->personality == BOT_PERS_AGGRESSIVE ) reactionDelay *= 0.8f;
      else if ( bot->personality == BOT_PERS_CAUTIOUS ) reactionDelay *= 1.2f;

      // Occasional hesitation: freeze on the trigger briefly after spotting someone
      if ( ( Entity * )bot->enemy == ( Entity * )visibleEnemy &&
           ( level.time - bot->enemyFirstSeenTime ) < FRAMETIME * 1.5f )
      {
         float hesChance = 0.35f * ( 1.0f - skillFrac );
         if ( bot->personality == BOT_PERS_CAUTIOUS ) hesChance += 0.1f * ( 1.0f - skillFrac );
         if ( Bot_Rand01() < hesChance )
            bot->hesitateUntilTime = level.time + reactionDelay + 0.25f + Bot_Rand01() * 0.45f;
      }

      if ( ( level.time - bot->enemyFirstSeenTime ) >= reactionDelay && level.time >= bot->hesitateUntilTime )
      {
         float yawErr   = fabsf( Bot_AngleNormalize180( desiredAngles.y - bot->viewAngles.y ) );
         float pitchErr = fabsf( desiredAngles.x - bot->viewAngles.x );
         float fireCone = 14.0f - 6.0f * skillFrac;

         if ( yawErr <= fireCone && pitchErr <= fireCone + 6.0f )
         {
            qboolean safeToFire = true;
            if ( curWeap && Bot_IsSplashWeapon( curWeap ) )
            {
               if ( enemyDist < 220.0f )
               {
                  safeToFire = false;
               }
               else
               {
                  Vector fwd;
                  bot->viewAngles.AngleVectors( &fwd, NULL, NULL );
                  trace_t splTr = G_Trace( muzzle, vec_zero, vec_zero, muzzle + fwd * 190.0f, pl, MASK_SHOT, "Bot_SplashSafe" );
                  if ( splTr.fraction < 1.0f && splTr.ent != visibleEnemy->edict )
                     safeToFire = false;
               }
            }
            if ( safeToFire && curWeap && curWeap->HasAmmo() )
               wantFire = true;
         }
      }
   }
   else
   {
      // Look along movement direction
      Vector lookVec = moveTarget - pl->worldorigin;
      desiredAngles = Bot_VecToAngles( lookVec );
      desiredAngles.x = Bot_Clamp( desiredAngles.x, -35.0f, 35.0f );
   }

   // Smooth turn rate scaled by skill
   // Slower at low skill (~110 deg/s at skill 2), unchanged ~680 deg/s at skill 10
   float maxTurnPerFrame = ( 70.0f + 520.0f * skillFrac * skillFrac + 90.0f * skillFrac ) * FRAMETIME;
   bot->viewAngles.x = Bot_ApproachAngle( bot->viewAngles.x, desiredAngles.x, maxTurnPerFrame );
   bot->viewAngles.y = Bot_ApproachAngle( bot->viewAngles.y, desiredAngles.y, maxTurnPerFrame );
   bot->viewAngles.z = 0.0f;

   // 5. Local obstacle / door / ledge feeler steering
   Vector viewFwd, viewRight;
   bot->viewAngles.AngleVectors( &viewFwd, &viewRight, NULL );
   viewFwd.z = 0.0f;
   if ( viewFwd.length() > 0.001f ) viewFwd.normalize();
   viewRight.z = 0.0f;
   if ( viewRight.length() > 0.001f ) viewRight.normalize();

   Vector steerDir = moveDir;
   qboolean wantJump = false;
   qboolean wantUse  = false;

   // Forward feelers along steerDir
   Vector waist = pl->worldorigin + Vector( 0, 0, 22.0f );
   Vector head  = pl->worldorigin + Vector( 0, 0, 52.0f );
   trace_t fwdLow  = G_Trace( waist, Vector( -12, -12, -8 ), Vector( 12, 12, 8 ), waist + steerDir * 56.0f, pl, MASK_PLAYERSOLID, "Bot_FeelLow" );
   trace_t fwdHigh = G_Trace( head,  Vector( -12, -12, -8 ), Vector( 12, 12, 8 ), head  + steerDir * 56.0f, pl, MASK_PLAYERSOLID, "Bot_FeelHigh" );

   qboolean approachingLadder = false;
   if ( bot->wpPathLen > 0 && bot->wpPathIdx < bot->wpPathLen )
   {
      int curWpIdx = bot->wpPath[ bot->wpPathIdx ];
      if ( curWpIdx >= 0 && curWpIdx < s_numWaypoints &&
           ( s_waypoints[ curWpIdx ].flags & BOT_WP_FLAG_LADDER ) &&
           moveTarget.z > pl->worldorigin.z + 32.0f && moveDist < 140.0f )
      {
         approachingLadder = true;
      }
   }
   if ( !approachingLadder && moveTarget.z > pl->worldorigin.z + 32.0f )
   {
      trace_t ladRay = G_Trace( waist, vec_zero, vec_zero, waist + steerDir * 68.0f, pl, MASK_SOLID | CONTENTS_LADDER, "Bot_FeelLad" );
      if ( ladRay.fraction < 1.0f && ( ladRay.contents & CONTENTS_LADDER ) )
         approachingLadder = true;
   }

   if ( fwdLow.fraction < 1.0f && !approachingLadder )
   {
      if ( fwdLow.ent && fwdLow.ent->entity && fwdLow.ent->entity->isSubclassOf( Door ) )
      {
         if ( level.time >= bot->doorUseCooldown )
         {
            wantUse = true;
            bot->doorUseCooldown = level.time + 0.6f;
         }
      }
      else
      {
         // Distinguish a walkable stair (<= 18u, auto-stepped by player physics)
         // from a genuine crate/ledge, and NEVER jump over a railing into lava or a pit!
         qboolean canSafeJump = false;
         if ( fwdHigh.fraction >= 0.9f && pl->groundentity && level.time >= bot->nextJumpTime )
         {
            Vector stepStart = pl->worldorigin + Vector( 0, 0, 24.0f );
            trace_t stepTr = G_Trace( stepStart, Vector( -12, -12, -4 ), Vector( 12, 12, 4 ), stepStart + steerDir * 48.0f, pl, MASK_PLAYERSOLID, "Bot_StepCheck" );
            if ( stepTr.fraction < 0.92f )
            {
               // Real vertical obstacle (> 18u). Verify landing beyond it is NOT lava or a deep pit.
               float d1 = 0.0f, d2 = 0.0f;
               Vector land1 = pl->worldorigin + steerDir * 72.0f + Vector( 0, 0, 44.0f );
               Vector land2 = pl->worldorigin + steerDir * 112.0f + Vector( 0, 0, 44.0f );
               qboolean bad1 = Bot_IsLavaBelow( land1, 1024.0f, &d1 ) || ( d1 > 220.0f );
               qboolean bad2 = Bot_IsLavaBelow( land2, 1024.0f, &d2 ) || ( d2 > 220.0f );
               if ( !bad1 && !bad2 )
                  canSafeJump = true;
            }
            else
            {
               // Walkable stair/curb; no jump needed and no wall-follow needed.
               goto skip_wall_fan;
            }
         }

         if ( canSafeJump )
         {
            // Low crate / step: jump over it
            wantJump = true;
            bot->nextJumpTime = level.time + 0.85f;
         }
         else
         {
            // Blocked by a wall or railing over hazard. Probe a fan of safe directions.
            float yaw = ( float )atan2( steerDir.y, steerDir.x );
            float bestScore = -1e9f;
            Vector bestDir = steerDir * -1.0f;
            static const float offs[] = { 0.6f, 1.1f, 1.6f, 2.1f, 2.6f };
            for ( int side = -1; side <= 1; side += 2 )
            {
               for ( int o = 0; o < 5; o++ )
               {
                  float a = yaw + ( float )side * offs[ o ];
                  Vector dir( cosf( a ), sinf( a ), 0.0f );
                  trace_t tr = G_Trace( waist, Vector( -10, -10, -8 ), Vector( 10, 10, 8 ), waist + dir * 96.0f, pl, MASK_PLAYERSOLID, "Bot_FeelFan" );
                  if ( tr.fraction <= 0.35f )
                     continue;
                  if ( !Bot_IsDirectionSafe( pl, pl->worldorigin, dir, 64.0f, 236.0f ) )
                     continue;
                  float score = tr.fraction * 2.0f + ( dir * steerDir );
                  if ( level.time < bot->wallFollowUntil && side == bot->wallFollowSide )
                     score += 0.6f;
                  if ( score > bestScore )
                  {
                     bestScore = score;
                     bestDir = dir;
                     bot->wallFollowSide = side;
                  }
               }
            }
            steerDir = bestDir;
            bot->wallFollowUntil = level.time + 0.8f;
         }
      }
   }
skip_wall_fan:

   // Deep hazard / pit check ahead along steerDir
   // v20: restore v18 main forward drop checks on gluttony and sindm6 only
   float steerDropLim = ( approachingLadder && moveDist < 80.0f ) ? 0.0f :
      ( ( !Q_stricmp( level.mapname.c_str(), "gluttony" ) || !Q_stricmp( level.mapname.c_str(), "sindm6" ) ) ? ( ( !visibleEnemy && moveTarget.z < pl->worldorigin.z - 120.0f ) ? 240.0f : 200.0f ) : 236.0f );
   if ( !Bot_IsDirectionSafe( pl, pl->worldorigin, steerDir, 56.0f, steerDropLim ) )
   {
      float yaw = ( float )atan2( steerDir.y, steerDir.x );
      static const float escOffs[] = { 0.6f, -0.6f, 1.2f, -1.2f, 1.8f, -1.8f, 2.4f, -2.4f, 3.14159f };
      Vector safeDir = steerDir * -1.0f;
      for ( int o = 0; o < 9; o++ )
      {
         float a = yaw + escOffs[ o ];
         Vector cand( cosf( a ), sinf( a ), 0.0f );
         if ( Bot_IsDirectionSafe( pl, pl->worldorigin, cand, 64.0f, 236.0f ) )
         {
            trace_t tr = G_Trace( waist, Vector( -10, -10, -8 ), Vector( 10, 10, 8 ), waist + cand * 64.0f, pl, MASK_PLAYERSOLID, "Bot_DropEsc" );
            if ( tr.fraction > 0.35f )
            {
               safeDir = cand;
               break;
            }
         }
      }
      steerDir = safeDir;
      wantJump = false;
   }

   // 6. Combat movement: circle-strafe and range control
   float desiredFwd = 0.0f;
   float desiredSide = 0.0f;

   if ( visibleEnemy && bot->goalType == BOT_GOAL_ENEMY )
   {
      if ( level.time >= bot->nextStrafeSwitchTime )
      {
         bot->strafeDir = ( Bot_Rand01() < 0.5f ) ? -1 : 1;
         bot->nextStrafeSwitchTime = level.time + 0.6f + Bot_Rand01() * 0.9f;
      }

      // Check side clearance and lava/pit safety for strafe
      Vector strafeVec = viewRight * ( float )( bot->strafeDir );
      Vector sideCheck = waist + strafeVec * 44.0f;
      trace_t sideTr = G_Trace( waist, vec_zero, vec_zero, sideCheck, pl, MASK_PLAYERSOLID, "Bot_Strafe" );
      if ( sideTr.fraction < 0.8f || !Bot_IsDirectionSafe( pl, pl->worldorigin, strafeVec, 64.0f, 236.0f ) )
         bot->strafeDir = -bot->strafeDir;

      // Range control based on weapon and personality
      Weapon *curWeap = pl->CurrentWeapon();
      float idealDist = 340.0f;
      if ( curWeap )
      {
         const char *cls = curWeap->getClassname();
         if ( cls && !Q_stricmp( cls, "weapon_shotgun" ) )      idealDist = 170.0f;
         else if ( cls && !Q_stricmp( cls, "weapon_sniperrifle" ) ) idealDist = 650.0f;
         else if ( Bot_IsSplashWeapon( curWeap ) )              idealDist = 420.0f;
      }

      if ( bot->personality == BOT_PERS_AGGRESSIVE )     idealDist *= 0.45f;   // rusher charges in
      else if ( bot->personality == BOT_PERS_CAUTIOUS )  idealDist *= 1.7f;    // cautious keeps distance
      else if ( bot->personality == BOT_PERS_CAMPER )    idealDist *= 1.2f;

      if ( enemyDist > idealDist + 80.0f )      desiredFwd = 400.0f;
      else if ( enemyDist < idealDist - 80.0f ) desiredFwd = -320.0f;
      else                                      desiredFwd = 0.0f;

      desiredSide = ( float )( bot->strafeDir ) * ( 260.0f + 140.0f * skillFrac );
      if ( bot->personality == BOT_PERS_CAMPER )
      {
         // Hold the spot: don't chase, just small sidesteps while shooting.
         if ( desiredFwd > 0.0f ) desiredFwd = 0.0f;
         desiredSide *= 0.45f;
      }
      else if ( bot->personality == BOT_PERS_AGGRESSIVE && desiredFwd >= 0.0f )
      {
         desiredFwd = 400.0f;   // rusher keeps pressing
      }

      // Retreat: back off while still strafing and shooting
      if ( level.time < bot->retreatUntilTime )
         desiredFwd = -340.0f;

      // Just got shot: sharp dodge
      if ( level.time < bot->hurtReactUntilTime )
         desiredSide = ( float )( bot->hurtStrafeDir ) * 400.0f;

      // Occasional combat dodge jump (much rarer than before; never near lava/pits)
      if ( pl->groundentity && level.time >= bot->nextCombatJumpTime )
      {
         float jumpChance = 0.025f + 0.035f * skillFrac;
         if ( bot->personality == BOT_PERS_AGGRESSIVE ) jumpChance += 0.02f;
         if ( level.time < bot->hurtReactUntilTime ) jumpChance += 0.06f;
         if ( Bot_Rand01() < jumpChance )
         {
            wantJump = true;
            bot->nextCombatJumpTime = level.time + 3.5f + Bot_Rand01() * 3.0f;
         }
         else
         {
            bot->nextCombatJumpTime = level.time + 1.0f;
         }
      }
   }
   else
   {
      // Project steerDir onto current viewFwd / viewRight
      desiredFwd  = ( steerDir * viewFwd )   * 400.0f;
      desiredSide = ( steerDir * viewRight ) * 400.0f;

      // Camper holding its spot: stand and watch instead of wandering off.
      if ( bot->personality == BOT_PERS_CAMPER && bot->campSet && !visibleEnemy )
      {
         Vector dc = bot->campPos - pl->worldorigin;
         dc.z = 0.0f;
         if ( dc.length() < 90.0f )
         {
            desiredFwd = 0.0f;
            desiredSide = 0.0f;
         }
      }

      // Keep moving: if the goal is basically reached and nothing to do, pick a new one
      if ( !visibleEnemy && moveDist < 40.0f && fabsf( moveTarget.z - pl->worldorigin.z ) < 56.0f &&
           level.time >= bot->unstuckUntilTime &&
           !( bot->personality == BOT_PERS_CAMPER && bot->campSet ) )
      {
         bot->goalType = BOT_GOAL_NONE;
         bot->nextGoalEvalTime = 0.0f;
      }

      // Shot from somewhere unseen: dodge and look for the attacker
      if ( level.time < bot->hurtReactUntilTime )
         desiredSide += ( float )( bot->hurtStrafeDir ) * 300.0f;

      // No random roaming hops; bots only jump for obstacles, climbs, escapes, or rare combat dodges.
   }

   // Low health / retreat while an enemy is visible: the goal is usually a health
   // item, so blend in a backpedal away from the enemy and keep dodging.
   if ( visibleEnemy && bot->goalType != BOT_GOAL_ENEMY )
   {
      float healthBreak = 45.0f;
      if ( bot->personality == BOT_PERS_AGGRESSIVE ) healthBreak = 30.0f;
      else if ( bot->personality == BOT_PERS_CAUTIOUS ) healthBreak = 55.0f;
      if ( pl->health < healthBreak || level.time < bot->retreatUntilTime )
      {
         // view faces the enemy here, so negative forward backs away
         desiredFwd = Bot_Clamp( desiredFwd - 260.0f, -400.0f, 400.0f );
         if ( level.time >= bot->nextStrafeSwitchTime )
         {
            bot->strafeDir = ( Bot_Rand01() < 0.5f ) ? -1 : 1;
            bot->nextStrafeSwitchTime = level.time + 0.6f + Bot_Rand01() * 0.9f;
         }
         desiredSide = Bot_Clamp( desiredSide + ( float )( bot->strafeDir ) * 220.0f, -400.0f, 400.0f );
         if ( pl->groundentity && level.time >= bot->nextCombatJumpTime )
         {
            if ( Bot_Rand01() < 0.06f )
            {
               wantJump = true;
               bot->nextCombatJumpTime = level.time + 3.5f + Bot_Rand01() * 2.5f;
            }
            else
            {
               bot->nextCombatJumpTime = level.time + 1.0f;
            }
         }
      }
   }

   // 7. Ladder, lift-riding & water handling
   qboolean onLadder = ( ( gi.pointcontents( const_cast<float *>( waist.vec3() ) ) |
                           gi.pointcontents( const_cast<float *>( ( pl->worldorigin + Vector( 0, 0, 48.0f ) ).vec3() ) ) |
                           gi.pointcontents( const_cast<float *>( ( pl->worldorigin + Vector( 0, 0, 64.0f ) ).vec3() ) ) ) & CONTENTS_LADDER ) ? true : false;
   qboolean onMovingLift = ( pl->groundentity && pl->groundentity->entity &&
                             pl->groundentity->entity->velocity.z > 8.0f ) ? true : false;

   // Unlock water-exit escape only once genuinely out of water (waterlevel == 0) or on safety timeout.
   // Never drop a shore/lift lock while still wading at waterlevel == 1, which caused bots to slide back in.
   if ( bot->waterLadderLocked )
   {
      qboolean onDryGround = ( pl->waterlevel == 0 && pl->groundentity && !onLadder ) ? true : false;
      if ( onDryGround ||
           ( pl->waterlevel == 0 && !onLadder && pl->worldorigin.z >= bot->waterLadderTargetZ ) ||
           level.time >= bot->waterLadderUntil + 15.0f )
      {
         bot->waterLadderLocked = false;
         bot->waterLadderUntil = 0.0f;
         bot->waterLadderStraight = false;
         bot->waterExitType = 0;
      }
   }
   else if ( pl->waterlevel < 2 )
   {
      bot->waterLadderUntil = 0.0f;
      bot->waterExitType = 0;
   }

   if ( onMovingLift )
   {
      // Ride the lift smoothly instead of walking off the edge mid-ascent
      Entity *liftEnt = pl->groundentity->entity;
      Vector liftCenter( 0.5f * ( liftEnt->edict->absmin[ 0 ] + liftEnt->edict->absmax[ 0 ] ),
                         0.5f * ( liftEnt->edict->absmin[ 1 ] + liftEnt->edict->absmax[ 1 ] ),
                         pl->worldorigin.z );
      Vector toCenter = liftCenter - pl->worldorigin;
      toCenter.z = 0.0f;
      if ( toCenter.length() > 16.0f )
      {
         toCenter.normalize();
         desiredFwd  = ( toCenter * viewFwd ) * 160.0f;
         desiredSide = ( toCenter * viewRight ) * 160.0f;
      }
      else
      {
         desiredFwd = 0.0f;
         desiredSide = 0.0f;
      }
      wantJump = false;
   }
   else if ( onLadder )
   {
      // Face the ladder / moveTarget horizontally and climb steadily without strafing off
      Vector ladDir = moveTarget - pl->worldorigin;
      ladDir.z = 0.0f;
      if ( ladDir.length() > 4.0f )
      {
         Vector ladAng = Bot_VecToAngles( ladDir );
         bot->viewAngles.y = Bot_ApproachAngle( bot->viewAngles.y, ladAng.y, 540.0f * FRAMETIME );
      }
      desiredFwd = 400.0f;
      desiredSide = 0.0f;
      if ( moveTarget.z < pl->worldorigin.z - 56.0f )
      {
         bot->viewAngles.x = 45.0f;
         ucmd->upmove = -200;
      }
      else
      {
         bot->viewAngles.x = -45.0f;
         ucmd->upmove = 200;
      }
      wantJump = false;
   }
   else if ( pl->waterlevel >= 2 || ( bot->waterLadderLocked && pl->waterlevel >= 1 ) )
   {
      // In water (deep, or wading out while locked onto a water exit): consider ladders, lifts,
      // jump pads, and dry shore slopes/stairs within
      // a reachable vertical band near the water. Keep escaping even when an enemy is visible.
      qboolean needNewExit = ( !bot->waterLadderLocked || level.time >= bot->waterLadderUntil ) ? true : false;
      if ( needNewExit )
      {
         qboolean gotExit = false;
         float bestScore = 1e9f;
         Vector bestPos = vec_zero;
         int bestType = 0;
         Vector eyeWater = pl->worldorigin + Vector( 0, 0, 48.0f );

         auto evalCandidate = [&]( const Vector &candPos, int cType, float typeBias, qboolean skipLos, edict_t *ignoreEnt = NULL )
         {
            Vector dd = candPos - pl->worldorigin;
            float d = sqrtf( dd.x * dd.x + dd.y * dd.y );
            if ( d < 20.0f ) return;
            float avoidPen = 0.0f;
            for ( int ai = 0; ai < 4; ai++ )
            {
               if ( level.time < bot->waterExitAvoidUntil[ ai ] )
               {
                  Vector da = candPos - bot->waterExitAvoid[ ai ];
                  da.z = 0.0f;
                  if ( da.length() < 140.0f )
                  {
                     avoidPen = 2600.0f;
                     break;
                  }
               }
            }
            float losPen = 0.0f;
            if ( !skipLos )
            {
               trace_t los = G_Trace( eyeWater, vec_zero, vec_zero, candPos + Vector( 0, 0, 24.0f ), pl, MASK_SOLID, "Bot_WaterExitLOS" );
               if ( los.fraction < 0.88f && ( !ignoreEnt || los.ent != ignoreEnt ) )
                  losPen = 420.0f;
            }
            float sc = d + losPen + avoidPen + typeBias;
            if ( sc < bestScore )
            {
               bestScore = sc;
               bestPos = candPos;
               bestType = cType;
               gotExit = true;
            }
         };

         // Pass 1: Waypoint-based ladders, lifts, and dry shore/bank waypoints within reachable vertical band
         for ( int wi = 0; wi < s_numWaypoints; wi++ )
         {
            const BotWaypoint &wp = s_waypoints[ wi ];
            Vector dd = wp.origin - pl->worldorigin;
            float d = sqrtf( dd.x * dd.x + dd.y * dd.y );
            if ( d < 24.0f || d > 1800.0f )
               continue;

            if ( wp.flags & BOT_WP_FLAG_LADDER )
            {
               if ( dd.z >= -64.0f && dd.z <= 190.0f )
                  evalCandidate( wp.origin, 1, 0.0f, false );
            }
            else if ( wp.flags & BOT_WP_FLAG_LIFT )
            {
               if ( dd.z >= -180.0f && dd.z <= 180.0f && d <= 1400.0f )
                  evalCandidate( wp.origin, 2, -30.0f, false );
            }
            else if ( dd.z >= -24.0f && dd.z <= 42.0f && d <= 750.0f && d >= 48.0f )
            {
               if ( !BotNav_IsWaterPoint( wp.origin + Vector( 0, 0, 8.0f ) ) &&
                    !BotNav_IsWaterPoint( wp.origin + Vector( 0, 0, 28.0f ) ) )
               {
                  float lipPen = ( dd.z > 0.0f ) ? ( dd.z * 4.0f ) : 0.0f;
                  evalCandidate( wp.origin, 4, 180.0f + lipPen, false );
               }
            }
         }

         // Pass 2: Active lift and jump-pad (trigger_push / trigger_pushany) entities near water height
         for ( edict_t *ed = active_edicts.next; ed != &active_edicts; ed = ed->next )
         {
            if ( !ed->inuse || !ed->entity )
               continue;
            Entity *ent = ed->entity;
            const char *cls = ent->getClassname();
            if ( !cls )
               continue;
            qboolean isLiftEnt = ( !Q_stricmp( cls, "func_plat" ) ||
                                   ( !Q_stricmp( cls, "func_scriptobject" ) && BotNav_NameLooksLikeLift( ent->TargetName() ) ) ) ? true : false;
            qboolean isPushEnt = ( !Q_stricmp( cls, "trigger_push" ) || !Q_stricmp( cls, "trigger_pushany" ) ) ? true : false;
            if ( !isLiftEnt && !isPushEnt )
               continue;

            Vector center( 0.5f * ( ed->absmin[ 0 ] + ed->absmax[ 0 ] ),
                           0.5f * ( ed->absmin[ 1 ] + ed->absmax[ 1 ] ),
                           isLiftEnt ? ed->absmax[ 2 ] : 0.5f * ( ed->absmin[ 2 ] + ed->absmax[ 2 ] ) );
            qboolean isJumpPad = ( isPushEnt && BotNav_IsUpwardJumpPad( ent, center ) ) ? true : false;
            if ( !isLiftEnt && !isJumpPad )
               continue;
            Vector dd = center - pl->worldorigin;
            float d = sqrtf( dd.x * dd.x + dd.y * dd.y );
            if ( isLiftEnt )
            {
               if ( dd.z >= -220.0f && dd.z <= 180.0f && d >= 20.0f && d <= 1600.0f )
                  evalCandidate( center, 2, -160.0f, false, ed );
            }
            else if ( isJumpPad )
            {
               if ( dd.z >= -64.0f && dd.z <= 190.0f && d >= 20.0f && d <= 1800.0f )
                  evalCandidate( center, 3, -120.0f, false, ed );
            }
         }

         // Pass 3: 36-direction (10 deg) ray scan for water-surface ladders
         static const float scanZ[ 2 ] = { 48.0f, 96.0f };
         for ( int zi = 0; zi < 2; zi++ )
         {
            Vector scanOrigin = pl->worldorigin + Vector( 0, 0, scanZ[ zi ] );
            for ( int d = 0; d < 36; d++ )
            {
               float yaw = ( float )d * 10.0f;
               Vector rdir( cosf( yaw * ( float )( M_PI / 180.0f ) ), sinf( yaw * ( float )( M_PI / 180.0f ) ), 0.0f );
               trace_t tr = G_Trace( scanOrigin, vec_zero, vec_zero, scanOrigin + rdir * 1400.0f, pl, MASK_SOLID | CONTENTS_LADDER, "Bot_WaterLadScan" );
               if ( tr.fraction < 1.0f && ( tr.contents & CONTENTS_LADDER ) )
               {
                  Vector hitPos( tr.endpos[ 0 ], tr.endpos[ 1 ], tr.endpos[ 2 ] );
                  evalCandidate( hitPos, 1, 0.0f, true );
               }
            }
         }

         // Pass 4: 18-direction nearby dry shore/slope probe (out to 450u)
         for ( int d = 0; d < 18; d++ )
         {
            float yaw = ( float )d * 20.0f;
            Vector rdir( cosf( yaw * ( float )( M_PI / 180.0f ) ), sinf( yaw * ( float )( M_PI / 180.0f ) ), 0.0f );
            for ( float dist = 120.0f; dist <= 450.0f; dist += 110.0f )
            {
               Vector probeTop = eyeWater + rdir * dist;
               trace_t horiz = G_Trace( eyeWater, vec_zero, vec_zero, probeTop, pl, MASK_SOLID, "Bot_WaterShoreH" );
               if ( horiz.fraction < 0.95f )
                  break;
               trace_t down = G_Trace( probeTop, Vector( -12, -12, 0 ), Vector( 12, 12, 0 ), probeTop - Vector( 0, 0, 96.0f ), pl, MASK_SOLID, "Bot_WaterShoreD" );
               if ( down.fraction < 1.0f && !down.startsolid && down.plane.normal[ 2 ] > 0.65f )
               {
                  Vector land( down.endpos[ 0 ], down.endpos[ 1 ], down.endpos[ 2 ] );
                  float lipDz = land.z - pl->worldorigin.z;
                  if ( lipDz <= 42.0f &&
                       !BotNav_IsWaterPoint( land + Vector( 0, 0, 16.0f ) ) )
                  {
                     float lipPen = ( lipDz > 0.0f ) ? ( lipDz * 4.0f ) : 0.0f;
                     evalCandidate( land, 4, 120.0f + lipPen, true );
                     break;
                  }
               }
            }
         }

         if ( gotExit )
         {
            bot->waterLadderPos = bestPos;
            bot->waterExitType = bestType;
            bot->waterLadderUntil = level.time + 12.0f;
            bot->waterLadderLocked = true;
            if ( bestType == 4 )
               bot->waterLadderTargetZ = bestPos.z - 16.0f;
            else if ( bestType == 3 )
               bot->waterLadderTargetZ = bestPos.z + 24.0f;
            else if ( bestType == 2 )
               bot->waterLadderTargetZ = pl->worldorigin.z + 110.0f;
            else
               bot->waterLadderTargetZ = pl->worldorigin.z + 140.0f;
            Vector d0 = bestPos - pl->worldorigin; d0.z = 0.0f;
            bot->waterLadderLastDist = d0.length();
            bot->waterLadderProgTime = level.time + 3.0f;
            bot->waterLadderStraight = false;
            if ( !visibleEnemy )
            {
               bot->goalType = BOT_GOAL_ROAM;
               bot->goalEntity = NULL;
               bot->goalPos = bestPos;
               bot->nextGoalEvalTime = level.time + 4.0f;
               Bot_ClearAllPaths( bot );
            }
         }
      }

      qboolean diveForLift = false;
      if ( bot->waterLadderLocked )
      {
         Vector swimDir = bot->waterLadderPos - pl->worldorigin;
         swimDir.z = 0.0f;
         float curDist = swimDir.length();

         // Progress check: if distance to exit shrinks by >=32u, reset the timer;
         // when already positioned over a lift (curDist < 56u), allow extra time for it to trigger/rise
         // instead of blacklisting it after 3s just because horizontal distance can no longer shrink.
         float progGrace = ( bot->waterExitType == 2 && curDist < 56.0f ) ? 6.0f : 3.0f;
         if ( curDist < bot->waterLadderLastDist - 32.0f )
         {
            bot->waterLadderLastDist = curDist;
            bot->waterLadderProgTime = level.time + progGrace;
         }
         else if ( bot->waterExitType == 2 && curDist < 56.0f && bot->waterLadderLastDist >= 56.0f )
         {
            bot->waterLadderLastDist = curDist;
            bot->waterLadderProgTime = level.time + 6.0f;
         }
         else if ( level.time >= bot->waterLadderProgTime )
         {
            int slot = bot->waterExitAvoidNext & 3;
            bot->waterExitAvoid[ slot ] = bot->waterLadderPos;
            bot->waterExitAvoidUntil[ slot ] = level.time + 10.0f;
            bot->waterExitAvoidNext++;
            bot->waterLadderLocked = false;
            bot->waterLadderUntil = 0.0f;
            bot->waterExitType = 0;
         }

         if ( bot->waterLadderLocked && curDist > 4.0f )
         {
            swimDir *= ( 1.0f / curDist );

            // Route around walls/pillars in water instead of pushing straight into them
            if ( curDist > 64.0f )
            {
               trace_t fwdW = G_Trace( waist, Vector( -14, -14, -12 ), Vector( 14, 14, 12 ), waist + swimDir * 72.0f, pl, MASK_PLAYERSOLID, "Bot_WaterAvoid" );
               if ( fwdW.fraction < 0.85f && !( fwdW.contents & CONTENTS_LADDER ) )
               {
                  float baseYaw = ( float )atan2( swimDir.y, swimDir.x );
                  static const float offs[ 6 ] = { 0.785f, -0.785f, 1.571f, -1.571f, 2.356f, -2.356f };
                  float bestDetScore = -1e9f;
                  Vector bestDetDir = swimDir;
                  int bestSide = bot->waterAvoidSide;
                  for ( int oi = 0; oi < 6; oi++ )
                  {
                     float ang = baseYaw + offs[ oi ];
                     Vector candDir( cosf( ang ), sinf( ang ), 0.0f );
                     trace_t trD = G_Trace( waist, Vector( -12, -12, -10 ), Vector( 12, 12, 10 ), waist + candDir * 96.0f, pl, MASK_PLAYERSOLID, "Bot_WaterDetour" );
                     int side = ( offs[ oi ] > 0.0f ) ? 1 : -1;
                     float sc = trD.fraction - 0.12f * fabsf( offs[ oi ] );
                     if ( level.time < bot->waterAvoidUntil && side == bot->waterAvoidSide )
                        sc += 0.18f;
                     if ( sc > bestDetScore )
                     {
                        bestDetScore = sc;
                        bestDetDir = candDir;
                        bestSide = side;
                     }
                  }
                  swimDir = bestDetDir;
                  bot->waterAvoidSide = bestSide;
                  bot->waterAvoidUntil = level.time + 1.5f;
               }
            }

            if ( bot->waterExitType == 2 && curDist < 120.0f )
            {
               if ( bot->waterLadderPos.z < pl->worldorigin.z - 32.0f )
               {
                  diveForLift = true;
               }
               else if ( curDist < 80.0f && !pl->groundentity && pl->waterlevel >= 2 )
               {
                  // Even if the lift waypoint was seeded at its top Z (e.g. gluttony savelift),
                  // dive down to touch and trigger the underwater platform below us.
                  trace_t liftDown = G_Trace( pl->worldorigin, Vector( -12, -12, 0 ), Vector( 12, 12, 0 ),
                                              pl->worldorigin - Vector( 0, 0, 256.0f ), pl, MASK_PLAYERSOLID, "Bot_WaterLiftDown" );
                  if ( liftDown.fraction < 1.0f && ( pl->worldorigin.z - liftDown.endpos[ 2 ] ) > 8.0f )
                     diveForLift = true;
               }
            }

            // Hold position smoothly over an underwater lift once close, instead of overshooting or strafing off it
            float moveSpeed = 400.0f;
            if ( bot->waterExitType == 2 && curDist < 48.0f )
               moveSpeed = ( curDist < 18.0f ) ? 0.0f : 160.0f;

            qboolean vaultingShore = ( bot->waterExitType == 4 && curDist < 72.0f ) ? true : false;
            if ( visibleEnemy && !vaultingShore )
            {
               // Keep aiming at the enemy while swimming toward the exit
               desiredFwd  = ( swimDir * viewFwd ) * moveSpeed;
               desiredSide = ( swimDir * viewRight ) * moveSpeed;
            }
            else
            {
               // When vaulting onto a shore bank (curDist < 72u), face the bank directly even in combat
               // because Quake2/SiN PM_CheckWaterJump traces along viewAngles forward!
               Vector swimAng = Bot_VecToAngles( swimDir );
               bot->viewAngles.y = Bot_ApproachAngle( bot->viewAngles.y, swimAng.y, vaultingShore ? ( 720.0f * FRAMETIME ) : ( 480.0f * FRAMETIME ) );
               if ( ( bot->waterExitType == 1 && curDist < 110.0f ) ||
                    ( bot->waterExitType == 4 && curDist < 96.0f ) )
               {
                  bot->viewAngles.x = vaultingShore ? -25.0f : -40.0f;
               }
               else
               {
                  bot->viewAngles.x = diveForLift ? 35.0f : -18.0f;
               }
               desiredFwd = moveSpeed;
               desiredSide = 0.0f;
            }

            // Always hop onto ladders and river banks when close, even while fighting an enemy!
            if ( ( ( bot->waterExitType == 1 && curDist < 110.0f ) ||
                   ( bot->waterExitType == 4 && curDist < 96.0f ) ) &&
                 level.time >= bot->nextJumpTime )
            {
               wantJump = true;
               bot->nextJumpTime = level.time + 0.45f;
            }
         }
      }
      else if ( !visibleEnemy )
      {
         desiredFwd = 400.0f;
      }
      if ( pl->waterlevel >= 2 )
      {
         if ( diveForLift )
            ucmd->upmove = -200;
         else if ( !( bot->waterLadderLocked && bot->waterExitType == 4 && ( ( int )( level.time * 4.0f ) & 1 ) ) )
            ucmd->upmove = 200; // pulse upmove briefly near shore so PMF_JUMP_HELD clears for water-jump
      }
      else if ( pl->waterlevel >= 1 && bot->waterLadderLocked &&
                ( bot->waterExitType == 1 || bot->waterExitType == 4 ) && wantJump )
         ucmd->upmove = 200;
   }

   // 8. Stuck detection & recovery
   // Horizontal movement only for flat ground, but exempt bots actively climbing a ladder or riding a lift.
   if ( level.time >= bot->stuckCheckTime )
   {
      Vector movedVec = pl->worldorigin - bot->stuckCheckOrigin;
      float movedZ = fabsf( movedVec.z );
      movedVec.z = 0.0f;
      float moved = movedVec.length();
      qboolean ridingVertical = ( ( onLadder && movedZ > 4.0f ) || onMovingLift ) ? true : false;
      qboolean tryingToMove = ( fabsf( desiredFwd ) > 60.0f || fabsf( desiredSide ) > 60.0f ||
                                level.time < bot->unstuckUntilTime );
      if ( !ridingVertical && moved < 24.0f && tryingToMove && pl->deadflag == DEAD_NO )
      {
         Vector fromAnchor = pl->worldorigin - bot->stuckAnchorPos;
         fromAnchor.z = 0.0f;
         qboolean sameEpisode = ( bot->stuckStreak > 0 ) &&
                                ( ( level.time - bot->lastStuckTime ) < 8.0f ||
                                  ( fromAnchor.length() < 220.0f && ( level.time - bot->lastStuckTime ) < 15.0f ) );
         if ( sameEpisode )
         {
            bot->stuckStreak++;
         }
         else
         {
            bot->stuckStreak = 1;
            bot->stuckAnchorPos = pl->worldorigin;
         }
         bot->lastStuckTime = level.time;

         // On repeat wedges, if the current goal is well above the bot, drop it briefly and
         // route to a reachable vertical connector or a reachable escape waypoint instead.
         qboolean goalWellAbove = ( bot->goalType != BOT_GOAL_NONE &&
                                    ( bot->goalPos.z - pl->worldorigin.z ) > 96.0f ) ? true : false;
         int escWp = -1;
         Vector escGuideDir = vec_zero;
         if ( bot->stuckStreak >= 2 && s_numWaypoints > 1 )
         {
            if ( goalWellAbove )
            {
               bot->highGoalAvoidPos = bot->goalPos;
               bot->highGoalAvoidUntil = level.time + 14.0f;
               if ( bot->stuckStreak == 2 )
                  escWp = BotNav_PickVerticalConnector( pl->worldorigin, 1200.0f );
            }
            if ( escWp < 0 )
            {
               float minEsc = 400.0f + 120.0f * ( float )( bot->stuckStreak - 2 );
               if ( minEsc > 800.0f ) minEsc = 800.0f;
               escWp = BotNav_PickEscapeWaypoint( pl->worldorigin, minEsc, bot->stuckAnchorPos, 260.0f );
            }
         }

         // Drop the current route and, for a few seconds, avoid goals near this spot
         // so the bot does not immediately walk back into the same corner.
         if ( bot->personality == BOT_PERS_CAMPER )
         {
            bot->campSet = false;
            bot->campLeaveUntil = level.time + 6.0f;
         }
         if ( bot->stuckStreak >= 3 )
         {
            bot->relocActive = false;
         }
         bot->stuckAvoidPos = pl->worldorigin;
         float avoidDur = 5.0f + 2.0f * ( float )bot->stuckStreak;
         if ( avoidDur > 15.0f ) avoidDur = 15.0f;
         bot->stuckAvoidUntil = level.time + avoidDur;

         if ( escWp >= 0 )
         {
            bot->goalType = BOT_GOAL_ROAM;
            bot->goalEntity = NULL;
            bot->goalPos = s_waypoints[ escWp ].origin;
            bot->lastRoamWp = escWp;
            bot->nextGoalEvalTime = level.time + 5.0f;
            Bot_PlanPathTo( bot, pl, bot->goalPos );
            if ( bot->wpPathLen > 0 )
            {
               int stepWp = ( bot->wpPathLen > 1 ) ? bot->wpPath[ 1 ] : bot->wpPath[ 0 ];
               escGuideDir = s_waypoints[ stepWp ].origin - pl->worldorigin;
               escGuideDir.z = 0.0f;
               if ( escGuideDir.length() > 1.0f ) escGuideDir.normalize();
               else escGuideDir = vec_zero;
            }
         }
         else
         {
            bot->goalType = BOT_GOAL_NONE;
            bot->goalEntity = NULL;
            bot->nextGoalEvalTime = 0.0f;
            bot->nextPathPlanTime = 0.0f;
            Bot_ClearAllPaths( bot );
         }

         // Look all around for the most open direction. On repeat wedges, penalize the
         // previous escape direction so the bot tries a different exit instead of repeating.
         Vector waistNow = pl->worldorigin + Vector( 0, 0, 22.0f );
         float bestScore = -1e9f;
         float bestYaw = Bot_AngleNormalize180( bot->viewAngles.y + 180.0f );
         for ( int d = 0; d < 16; d++ )
         {
            float yaw = ( float )d * 22.5f;
            Vector dir( cosf( yaw * ( float )( M_PI / 180.0 ) ), sinf( yaw * ( float )( M_PI / 180.0 ) ), 0.0f );
            trace_t tr = G_Trace( waistNow, Vector( -14, -14, -10 ), Vector( 14, 14, 10 ), waistNow + dir * 180.0f, pl, MASK_PLAYERSOLID, "Bot_UnstuckProbe" );
            float score = tr.fraction;
            if ( !Bot_IsDirectionSafe( pl, pl->worldorigin, dir, 64.0f, 236.0f ) )
               score -= 10.0f;
            if ( bot->stuckStreak == 1 )
            {
               float backBias = 0.12f * ( 0.5f + 0.5f * cosf( Bot_AngleNormalize180( yaw - ( bot->viewAngles.y + 180.0f ) ) * ( float )( M_PI / 180.0 ) ) );
               score += backBias;
            }
            else
            {
               float diffPrev = fabsf( Bot_AngleNormalize180( yaw - bot->prevUnstuckYaw ) );
               if ( diffPrev < 55.0f )
                  score -= 0.50f;
               if ( bot->stuckStreak >= 3 )
               {
                  float diffPrev2 = fabsf( Bot_AngleNormalize180( yaw - bot->prevUnstuckYaw2 ) );
                  if ( diffPrev2 < 55.0f )
                     score -= 0.45f;
                  score += Bot_Rand01() * 0.25f;
               }
               if ( escGuideDir.length() > 0.5f )
                  score += 0.22f * ( dir * escGuideDir );
            }
            if ( score > bestScore )
            {
               bestScore = score;
               bestYaw = yaw;
            }
         }
         bot->prevUnstuckYaw2 = bot->prevUnstuckYaw;
         bot->prevUnstuckYaw = bestYaw;
         bot->unstuckEscapeYaw = bestYaw;
         if ( bot->stuckStreak >= 2 )
            bot->unstuckStrafeDir = ( bot->unstuckStrafeDir >= 0 ) ? -1 : 1;
         else
            bot->unstuckStrafeDir = ( Bot_Rand01() < 0.5f ) ? -1 : 1;

         // Stay in recovery longer each time the bot wedges again in the same spot.
         float hold = 0.85f + 0.35f * ( float )( bot->stuckStreak - 1 );
         if ( hold > 2.0f ) hold = 2.0f;
         bot->unstuckUntilTime = level.time + hold;

         if ( b_debug && b_debug->value )
            gi.dprintf( "RadBots: '%s' stuck (streak %d, moved %.0f), backing out toward yaw %.0f for %.1fs\n",
                        bot->name, bot->stuckStreak, moved, bestYaw, hold );
      }
      else if ( bot->stuckStreak > 0 && level.time >= bot->unstuckUntilTime )
      {
         // Only clear the streak once recovery is done and the bot has truly escaped the area.
         Vector fromAnchor = pl->worldorigin - bot->stuckAnchorPos;
         fromAnchor.z = 0.0f;
         if ( fromAnchor.length() > 220.0f || ( level.time - bot->lastStuckTime ) > 10.0f )
         {
            bot->stuckStreak = 0;
         }
      }
      bot->stuckCheckOrigin = pl->worldorigin;
      bot->stuckCheckTime = level.time + 0.6f;
   }

   if ( level.time < bot->unstuckUntilTime )
   {
      float escapeYaw = bot->unstuckEscapeYaw;
      // On repeat wedges, swing the escape heading so a pinned bot slides clear of the obstacle.
      if ( bot->stuckStreak >= 2 )
         escapeYaw += ( float )bot->unstuckStrafeDir * 35.0f;

      // Turn to face out of the corner so forward movement leaves it.
      bot->viewAngles.y = Bot_ApproachAngle( bot->viewAngles.y, escapeYaw, 540.0f * FRAMETIME );

      Vector escFwd, escRight;
      bot->viewAngles.AngleVectors( &escFwd, &escRight, NULL );
      escFwd.z = 0.0f;
      escRight.z = 0.0f;
      if ( escFwd.length() > 0.001f ) escFwd.normalize();
      if ( escRight.length() > 0.001f ) escRight.normalize();

      Vector escDir( cosf( escapeYaw * ( float )( M_PI / 180.0 ) ), sinf( escapeYaw * ( float )( M_PI / 180.0 ) ), 0.0f );
      desiredFwd  = ( escDir * escFwd ) * 400.0f;
      desiredSide = ( escDir * escRight ) * 400.0f;
      // Keep sideways bias and allow hopping over low lips/crates on repeat wedges.
      if ( bot->stuckStreak >= 2 )
      {
         desiredSide = Bot_Clamp( desiredSide + ( float )bot->unstuckStrafeDir * 180.0f, -400.0f, 400.0f );
         if ( pl->groundentity && level.time >= bot->nextJumpTime )
         {
            Vector escLowStart = pl->worldorigin + Vector( 0, 0, 18.0f );
            trace_t escLow = G_Trace( escLowStart, Vector( -12, -12, -6 ), Vector( 12, 12, 6 ), escLowStart + escDir * 44.0f, pl, MASK_PLAYERSOLID, "Bot_UnstuckJump" );
            if ( ( escLow.fraction < 1.0f || bot->stuckStreak >= 3 ) &&
                 Bot_IsDirectionSafe( pl, pl->worldorigin, escDir, 84.0f, 236.0f ) )
            {
               wantJump = true;
               bot->nextJumpTime = level.time + 0.85f;
            }
         }
      }
      else
      {
         wantJump = false;
      }
      wantUse = true;
   }

   // 8b. Lingering: the bot keeps moving but stays inside one area (a room or a loop).
   // Send it to a waypoint somewhere else and route there. (Skip while actively swimming to a water ladder.)
   if ( pl->deadflag == DEAD_NO && !bot->waterLadderLocked )
   {
      if ( bot->lingerCheckTime <= 0.0f )
      {
         bot->lingerOrigin = pl->worldorigin;
         bot->lingerCheckTime = level.time + 6.0f;
      }
      else if ( level.time >= bot->lingerCheckTime )
      {
         Vector span = pl->worldorigin - bot->lingerOrigin;
         span.z = 0.0f;
         qboolean fighting = ( visibleEnemy != NULL );
         qboolean holdingCamp = ( bot->personality == BOT_PERS_CAMPER && bot->campSet && bot->campArrivedTime > 0.0f );
         if ( !fighting && !holdingCamp && span.length() < 260.0f && level.time >= bot->unstuckUntilTime && s_numWaypoints > 1 )
         {
            int best = BotNav_PickEscapeWaypoint( pl->worldorigin, 400.0f, pl->worldorigin, 0.0f );
            float bestD = -1.0f;
            if ( best >= 0 )
            {
               Vector d = s_waypoints[ best ].origin - pl->worldorigin;
               d.z = 0.0f;
               bestD = d.length();
            }
            if ( best >= 0 && bestD > 300.0f )
            {
               bot->goalType = BOT_GOAL_ROAM;
               bot->goalEntity = NULL;
               bot->goalPos = s_waypoints[ best ].origin;
               bot->lastRoamWp = best;
               bot->nextGoalEvalTime = level.time + 6.0f;
               Bot_PlanPathTo( bot, pl, bot->goalPos );
               if ( b_debug && b_debug->value )
                  gi.dprintf( "RadBots: '%s' lingering (moved %.0f in 6s), heading for waypoint %d (%.0f away, path %d)\n",
                              bot->name, span.length(), best, bestD, bot->wpPathLen );
               
            }
         }
         bot->lingerOrigin = pl->worldorigin;
         bot->lingerCheckTime = level.time + 6.0f;
      }

      // 8c. Macro region lingering: bot keeps moving inside one room/wing/floor for too long.
      // Send it to a distant waypoint (or different floor) and temporarily avoid this region.
      if ( bot->regionAnchorTime <= 0.0f )
      {
         bot->regionAnchorPos = pl->worldorigin;
         bot->regionAnchorTime = level.time;
      }
      else
      {
         Vector rspan = pl->worldorigin - bot->regionAnchorPos;
         float rdz = fabsf( rspan.z );
         rspan.z = 0.0f;
         if ( rspan.length() > 460.0f || rdz > 140.0f )
         {
            bot->regionAnchorPos = pl->worldorigin;
            bot->regionAnchorTime = level.time;
         }
         else
         {
            qboolean activeCamper = ( bot->personality == BOT_PERS_CAMPER && bot->campSet && bot->campArrivedTime > 0.0f );
            if ( activeCamper && bot->enemy && ( level.time - bot->lastEnemySeenTime ) < 6.0f )
               bot->regionAnchorTime = level.time;

            // If an active relocation has stalled for 5s without leaving the wing, drop that
            // destination and pick a new one in a different direction!
            if ( bot->relocActive )
            {
               Vector relMoved = pl->worldorigin - bot->relocStartPos;
               float relDz = fabsf( relMoved.z );
               relMoved.z = 0.0f;
               if ( relMoved.length() > 520.0f || relDz > 140.0f )
               {
                  bot->relocActive = false;
                  bot->relocPrevDir = vec_zero;
               }
               else if ( ( level.time - bot->relocStartTime ) >= 5.0f && relMoved.length() < 340.0f &&
                         visibleEnemy == NULL && level.time >= bot->unstuckUntilTime && s_numWaypoints > 1 )
               {
                  Vector prev = bot->goalPos - pl->worldorigin;
                  prev.z = 0.0f;
                  if ( prev.length() > 1.0f ) prev.normalize();
                  bot->relocPrevDir = prev;
                  int esc = BotNav_PickEscapeWaypointDir( pl->worldorigin, 700.0f, bot->relocStartPos, 560.0f, bot->relocPrevDir );
                  if ( esc >= 0 )
                  {
                     bot->regionAvoidPos = bot->relocStartPos;
                     bot->regionAvoidUntil = level.time + 22.0f;
                     bot->goalType = BOT_GOAL_ROAM;
                     bot->goalEntity = NULL;
                     bot->goalPos = s_waypoints[ esc ].origin;
                     bot->lastRoamWp = esc;
                     bot->nextGoalEvalTime = level.time + 7.0f;
                     bot->relocStartTime = level.time;
                     Bot_PlanPathTo( bot, pl, bot->goalPos );
                     if ( b_debug && b_debug->value )
                        gi.dprintf( "RadBots: '%s' reloc stalled (moved %.0f in 5s), switching to wp %d (path %d)\n",
                                    bot->name, relMoved.length(), esc, bot->wpPathLen );
                  }
               }
            }

            float maxRegionSec = activeCamper ? 24.0f : 12.0f;
            if ( !bot->relocActive && ( level.time - bot->regionAnchorTime ) >= maxRegionSec &&
                 visibleEnemy == NULL && level.time >= bot->unstuckUntilTime && s_numWaypoints > 1 )
            {
               int esc = BotNav_PickEscapeWaypointDir( pl->worldorigin, 700.0f, bot->regionAnchorPos, 560.0f, bot->relocPrevDir );
               if ( esc < 0 )
                  esc = BotNav_PickEscapeWaypoint( pl->worldorigin, 400.0f, bot->regionAnchorPos, 260.0f );
               if ( esc >= 0 )
               {
                  if ( bot->personality == BOT_PERS_CAMPER )
                  {
                     bot->campSet = false;
                     bot->campLeaveUntil = level.time + 8.0f;
                  }
                  bot->regionAvoidPos = bot->regionAnchorPos;
                  bot->regionAvoidUntil = level.time + 22.0f;
                  bot->relocActive = true;
                  bot->relocStartPos = pl->worldorigin;
                  bot->relocStartTime = level.time;
                  bot->goalType = BOT_GOAL_ROAM;
                  bot->goalEntity = NULL;
                  bot->goalPos = s_waypoints[ esc ].origin;
                  bot->lastRoamWp = esc;
                  bot->nextGoalEvalTime = level.time + 7.0f;
                  Bot_PlanPathTo( bot, pl, bot->goalPos );
                  if ( b_debug && b_debug->value )
                     gi.dprintf( "RadBots: '%s' area linger (%.0fs in 460u), relocating to wp %d (path %d)\n",
                                 bot->name, level.time - bot->regionAnchorTime, esc, bot->wpPathLen );
               }
               bot->regionAnchorPos = pl->worldorigin;
               bot->regionAnchorTime = level.time;
            }
         }
      }
   }

   // 9. Fill usercmd_t (compensate for delta_angles!)
   short delta0 = pl->client ? pl->client->ps.pmove.delta_angles[ 0 ] : 0;
   short delta1 = pl->client ? pl->client->ps.pmove.delta_angles[ 1 ] : 0;
   short delta2 = pl->client ? pl->client->ps.pmove.delta_angles[ 2 ] : 0;

   ucmd->angles[ 0 ] = ( short )( ANGLE2SHORT( bot->viewAngles.x ) - delta0 );
   ucmd->angles[ 1 ] = ( short )( ANGLE2SHORT( bot->viewAngles.y ) - delta1 );
   ucmd->angles[ 2 ] = ( short )( ANGLE2SHORT( bot->viewAngles.z ) - delta2 );

   // Final universal hazard guard: applies to combat strafing, backpedaling, retreat,
   // hurt-dodging, roaming, and unstuck so bots never walk or jump into lava/hurt/pits.
   if ( pl->deadflag == DEAD_NO && !onLadder && pl->waterlevel < 2 && !onMovingLift )
   {
      Vector curFwd, curRight;
      bot->viewAngles.AngleVectors( &curFwd, &curRight, NULL );
      curFwd.z = 0.0f;
      curRight.z = 0.0f;
      if ( curFwd.length() > 0.001f ) curFwd.normalize();
      if ( curRight.length() > 0.001f ) curRight.normalize();

      Vector moveVec = curFwd * desiredFwd + curRight * desiredSide;
      float moveMag = moveVec.length();
      if ( moveMag > 20.0f )
      {
         Vector moveUnit = moveVec * ( 1.0f / moveMag );
         // v20: restore v18 main forward drop checks on gluttony and sindm6 only
         float dropLimit = ( approachingLadder && moveDist < 80.0f ) ? 0.0f :
            ( ( !Q_stricmp( level.mapname.c_str(), "gluttony" ) || !Q_stricmp( level.mapname.c_str(), "sindm6" ) ) ? ( ( !visibleEnemy && moveTarget.z < pl->worldorigin.z - 120.0f ) ? 240.0f : 220.0f ) : 236.0f );
         qboolean unsafeNear = !Bot_IsDirectionSafe( pl, pl->worldorigin, moveUnit, 48.0f, dropLimit );
         qboolean unsafeFar  = !Bot_IsDirectionSafe( pl, pl->worldorigin, moveUnit, 88.0f, 0.0f ); // strict lava/hurt/void check further out
         if ( unsafeNear || unsafeFar )
         {
            wantJump = false;
            float baseYaw = ( float )atan2( moveUnit.y, moveUnit.x );
            static const float guardOffs[] = { 0.52f, -0.52f, 1.05f, -1.05f, 1.57f, -1.57f, 2.09f, -2.09f, 2.62f, -2.62f, 3.14159f };
            qboolean foundSafe = false;
            Vector bestSafe = vec_zero;
            for ( int g = 0; g < 11; g++ )
            {
               float a = baseYaw + guardOffs[ g ];
               Vector cand( cosf( a ), sinf( a ), 0.0f );
               if ( !Bot_IsDirectionSafe( pl, pl->worldorigin, cand, 48.0f, 236.0f ) )
                  continue;
               if ( !Bot_IsDirectionSafe( pl, pl->worldorigin, cand, 84.0f, 0.0f ) )
                  continue;
               trace_t gtr = G_Trace( waist, Vector( -10, -10, -8 ), Vector( 10, 10, 8 ), waist + cand * 56.0f, pl, MASK_PLAYERSOLID, "Bot_GuardEsc" );
               if ( gtr.fraction > 0.30f )
               {
                  bestSafe = cand;
                  foundSafe = true;
                  break;
               }
            }
            if ( foundSafe )
            {
               float spd = ( moveMag > 400.0f ) ? 400.0f : moveMag;
               desiredFwd  = ( bestSafe * curFwd )   * spd;
               desiredSide = ( bestSafe * curRight ) * spd;
            }
            else
            {
               desiredFwd  = 0.0f;
               desiredSide = 0.0f;
            }
            bot->strafeDir = -bot->strafeDir;
         }
         else if ( wantJump )
         {
            // Never jump if landing further along our move/velocity vector is lava or a lethal drop
            if ( !Bot_IsDirectionSafe( pl, pl->worldorigin, moveUnit, 112.0f, 236.0f ) )
               wantJump = false;
         }
      }
      // Also check existing momentum toward lava (e.g. knockback or sprint) and actively brake
      Vector velH( pl->velocity.x, pl->velocity.y, 0.0f );
      float vlen = velH.length();
      if ( vlen > 100.0f )
      {
         Vector velUnit = velH * ( 1.0f / vlen );
         if ( !Bot_IsDirectionSafe( pl, pl->worldorigin, velUnit, 64.0f, 0.0f ) )
         {
            wantJump = false;
            Vector brake = velUnit * -1.0f;
            desiredFwd  = ( brake * curFwd )   * 400.0f;
            desiredSide = ( brake * curRight ) * 400.0f;
         }
      }
   }

   if ( pl->deadflag == DEAD_NO && !Q_stricmp( level.mapname.c_str(), "gluttony" ) )
      Bot21_GluttonyMove( bot, pl, ucmd, desiredFwd, desiredSide, wantJump, onLadder );

   if ( pl->deadflag == DEAD_NO && !Q_stricmp( level.mapname.c_str(), "railroad" ) )
      Bot22_RailroadMove( bot, pl, ucmd, desiredFwd, desiredSide, wantJump, onLadder );
   ucmd->forwardmove = ( short )Bot_Clamp( desiredFwd,  -400.0f, 400.0f );
   ucmd->sidemove    = ( short )Bot_Clamp( desiredSide, -400.0f, 400.0f );
   if ( wantJump )
   {
      ucmd->upmove = 200;
      ucmd->buttons |= BUTTON_JUMP;
   }
   if ( wantUse )
      ucmd->buttons |= BUTTON_USE;
   if ( wantFire )
   {
      ucmd->buttons |= BUTTON_ATTACK;
      s_lastCombatPos = pl->worldorigin;
      s_lastCombatTime = level.time;
   }
}

//-----------------------------------------------------------------------------
// Bot Slot Management
//-----------------------------------------------------------------------------
static qboolean Bot_NameInUse( const char *name )
{
   for ( int i = 0; i < game.maxclients; i++ )
   {
      edict_t *ed = &g_edicts[ i + 1 ];
      if ( ed->inuse && ed->client && !Q_stricmp( ed->client->pers.netname, name ) )
         return true;
   }
   return false;
}

static void Bot_PickUniqueName( char *out, size_t outSize )
{
   int start = rand() % s_numBotNames;
   for ( int i = 0; i < s_numBotNames; i++ )
   {
      const char *cand = s_botNames[ ( start + i ) % s_numBotNames ];
      if ( !Bot_NameInUse( cand ) )
      {
         strncpy( out, cand, outSize - 1 );
         out[ outSize - 1 ] = '\0';
         return;
      }
   }

   for ( int n = 1; n <= 99; n++ )
   {
      Com_sprintf( out, ( int )outSize, "RadBot_%d", n );
      if ( !Bot_NameInUse( out ) )
         return;
   }
   strncpy( out, "RadBot", outSize - 1 );
   out[ outSize - 1 ] = '\0';
}

static int Bot_CountActive( void )
{
   int count = 0;
   for ( int i = 0; i < MAX_CLIENTS; i++ )
   {
      if ( s_bots[ i ].active )
         count++;
   }
   return count;
}

static void Bot_RemoveSlot( int slot, qboolean announce )
{
   if ( slot < 0 || slot >= MAX_CLIENTS )
      return;
   BotState *bot = &s_bots[ slot ];
   if ( !bot->active )
      return;

   edict_t *ent = bot->edict;
   char oldName[ 32 ];
   strncpy( oldName, bot->name, sizeof( oldName ) - 1 );
   oldName[ sizeof( oldName ) - 1 ] = '\0';

   Bot_ResetState( bot );

   if ( ent )
   {
      if ( ent->entity )
      {
         delete ent->entity;
         ent->entity = NULL;
      }
      ent->inuse = false;
      gi.configstring( CS_PLAYERSKINS + slot, "" );
   }

   if ( announce && oldName[ 0 ] )
   {
      gi.bprintf( PRINT_HIGH, "%s left the game\n", oldName );
   }
}

qboolean Bot_IsBot( const edict_t *ent )
{
   if ( !ent || !g_edicts )
      return false;

   int num = ( int )( ent - g_edicts );
   if ( num < 1 || num > game.maxclients || num > MAX_CLIENTS )
      return false;

   int slot = num - 1;
   return ( s_bots[ slot ].active && s_bots[ slot ].edict == ent ) ? true : false;
}

void Bot_EvictForHuman( edict_t *ent )
{
   if ( !Bot_IsBot( ent ) )
      return;

   int slot = ( int )( ent - g_edicts ) - 1;
   gi.dprintf( "RadBots: evicting bot '%s' from slot %d for connecting human\n", s_bots[ slot ].name, slot + 1 );
   Bot_RemoveSlot( slot, true );
}

void Bot_OnClientDisconnect( edict_t *ent )
{
   if ( !Bot_IsBot( ent ) )
   {
      return;
   }

   int slot = ( int )( ent - g_edicts ) - 1;
   Bot_ResetState( &s_bots[ slot ] );
   gi.configstring( CS_PLAYERSKINS + slot, "" );
}

qboolean Bot_Spawn( const char *name, float skillOverride )
{
   if ( !deathmatch->value )
   {
      gi.dprintf( "RadBots: bots require deathmatch 1\n" );
      return false;
   }

   if ( !g_edicts || !game.clients || game.maxclients <= 0 )
      return false;

   // Allocate from the TOP client slot downward so joining humans naturally get slots 1, 2, ...
   int freeSlot = -1;
   int maxSlots = ( game.maxclients < MAX_CLIENTS ) ? game.maxclients : MAX_CLIENTS;
   for ( int i = maxSlots - 1; i >= 0; i-- )
   {
      edict_t *ed = &g_edicts[ i + 1 ];
      if ( !ed->inuse && !ed->entity && !s_bots[ i ].active )
      {
         freeSlot = i;
         break;
      }
   }

   if ( freeSlot < 0 )
   {
      gi.dprintf( "RadBots: no free client slots (maxclients = %d)\n", game.maxclients );
      return false;
   }

   edict_t *ent = &g_edicts[ freeSlot + 1 ];
   ent->client = &game.clients[ freeSlot ];

   char botName[ 32 ];
   if ( name && name[ 0 ] )
   {
      strncpy( botName, name, sizeof( botName ) - 1 );
      botName[ sizeof( botName ) - 1 ] = '\0';
   }
   else
   {
      Bot_PickUniqueName( botName, sizeof( botName ) );
   }

   // Give this bot a look no other active bot is using, walking the mixed-model table
   // from where the last bot left off, so bots that spawn together look different.
   int lookIdx = s_nextBotLook % s_numBotLooks;
   for ( int k = 0; k < s_numBotLooks; k++ )
   {
      int cand = ( s_nextBotLook + k ) % s_numBotLooks;
      qboolean used = false;
      for ( int j = 0; j < maxSlots; j++ )
      {
         if ( j == freeSlot || !s_bots[ j ].active )
            continue;
         edict_t *other = &g_edicts[ j + 1 ];
         if ( !other->client )
            continue;
         char otherModel[ MAX_QPATH ];
         strncpy( otherModel, other->client->pers.model, sizeof( otherModel ) - 1 );
         otherModel[ sizeof( otherModel ) - 1 ] = '\0';
         COM_StripExtension( otherModel, otherModel );
         if ( !Q_stricmp( otherModel, s_botLooks[ cand ].model ) &&
              !Q_stricmp( other->client->pers.skin, s_botLooks[ cand ].skin ) )
         {
            used = true;
            break;
         }
      }
      if ( !used )
      {
         lookIdx = cand;
         break;
      }
   }
   s_nextBotLook = ( lookIdx + 1 ) % s_numBotLooks;
   const char *modelName = s_botLooks[ lookIdx ].model;
   const char *skinName  = s_botLooks[ lookIdx ].skin;

   char userinfo[ MAX_INFO_STRING ];
   Com_sprintf( userinfo, sizeof( userinfo ),
                "\\name\\%s\\model\\%s\\skin\\%s\\fov\\90\\hand\\0",
                botName, modelName, skinName );

   // Initialize bot slot before G_ClientBegin so any hooks know this is a bot
   BotState *bot = &s_bots[ freeSlot ];
   Bot_ResetState( bot );
   bot->active = true;
   bot->slot = freeSlot;
   bot->edict = ent;
   strncpy( bot->name, botName, sizeof( bot->name ) - 1 );
   bot->name[ sizeof( bot->name ) - 1 ] = '\0';
   bot->skill = ( skillOverride >= 0.0f ) ? Bot_Clamp( skillOverride, 0.0f, 10.0f ) : -1.0f;

   // Mirror G_ClientConnect + G_ClientBegin
   G_InitClientResp( ent->client );
   G_InitClientPersistant( ent->client );
   G_ClientUserinfoChanged( ent, userinfo );
   G_ClientBegin( ent, false );

   if ( !ent->entity || !ent->entity->isSubclassOf( Player ) )
   {
      gi.dprintf( "RadBots: failed to spawn Player entity for '%s'\n", botName );
      Bot_RemoveSlot( freeSlot, false );
      return false;
   }

   Player *pl = ( Player * )ent->entity;
   bot->viewAngles = pl->angles;
   bot->stuckCheckOrigin = pl->worldorigin;
   bot->stuckCheckTime = level.time + 1.0f;
   bot->lastHealth = pl->health;
   Bot_AssignPersonality( bot );
   bot->lastScore = ent->client ? ent->client->resp.score : 0;
   bot->nextChatTime = level.time + 6.0f + Bot_Rand01() * 10.0f;
   bot->nextIdleChatRollTime = level.time + 15.0f + Bot_Rand01() * 20.0f;

   gi.dprintf( "RadBots: spawned '%s' in slot %d (skill %.0f) model %s skin %s\n",
               bot->name, freeSlot + 1, Bot_GetEffectiveSkill( bot ),
               ent->client ? ent->client->pers.model : modelName,
               ent->client ? ent->client->pers.skin : skinName );
   return true;
}

qboolean Bot_RemoveByName( const char *name )
{
   if ( name && !Q_stricmp( name, "all" ) )
   {
      int removed = 0;
      for ( int i = 0; i < MAX_CLIENTS; i++ )
      {
         if ( s_bots[ i ].active )
         {
            Bot_RemoveSlot( i, true );
            removed++;
         }
      }
      gi.dprintf( "RadBots: removed %d bot(s)\n", removed );
      return ( removed > 0 ) ? true : false;
   }

   if ( name && name[ 0 ] )
   {
      for ( int i = 0; i < MAX_CLIENTS; i++ )
      {
         if ( s_bots[ i ].active && !Q_stricmp( s_bots[ i ].name, name ) )
         {
            Bot_RemoveSlot( i, true );
            return true;
         }
      }
      gi.dprintf( "RadBots: no bot named '%s'\n", name );
      return false;
   }

   // Remove the lowest-indexed active bot
   for ( int i = 0; i < MAX_CLIENTS; i++ )
   {
      if ( s_bots[ i ].active )
      {
         Bot_RemoveSlot( i, true );
         return true;
      }
   }
   return false;
}

void Bot_List( edict_t *requester )
{
   int count = 0;
   gi.cprintf( requester, PRINT_HIGH, "=== RadBots (b_number=%.0f, b_skill=%.0f, waypoints=%d, pathnodes=%d) ===\n",
               b_number ? b_number->value : 0.0f,
               b_skill ? b_skill->value : 2.0f,
               s_numWaypoints,
               PathManager.NumNodes() );

   for ( int i = 0; i < MAX_CLIENTS; i++ )
   {
      if ( !s_bots[ i ].active || !s_bots[ i ].edict )
         continue;

      edict_t *ed = s_bots[ i ].edict;
      Player *pl = ( ed->entity && ed->entity->isSubclassOf( Player ) ) ? ( Player * )ed->entity : NULL;
      int score = ed->client ? ed->client->resp.score : 0;
      float hp = pl ? pl->health : 0.0f;
      const char *weap = ( pl && pl->CurrentWeapon() ) ? pl->CurrentWeapon()->getClassname() : "none";

      gi.cprintf( requester, PRINT_HIGH, "  slot %2d: %-16s skill=%-2.0f %-10s score=%-3d hp=%-3.0f weap=%s\n",
                  i + 1, s_bots[ i ].name, Bot_GetEffectiveSkill( &s_bots[ i ] ), Bot_PersonalityName( s_bots[ i ].personality ), score, hp, weap );
      count++;
   }

   if ( count == 0 )
      gi.cprintf( requester, PRINT_HIGH, "  (no active bots)\n" );
}

//-----------------------------------------------------------------------------
// Lifecycle Hooks
//-----------------------------------------------------------------------------
void Bot_InitGame( void )
{
   if ( !s_real_unicast && gi.unicast )
   {
      s_real_unicast = gi.unicast;
      gi.unicast = Bot_SafeUnicast;
   }
   b_number = gi.cvar( "b_number", "0", 0 );
   b_skill  = gi.cvar( "b_skill",  "2", 0 );
   b_debug  = gi.cvar( "b_debug",  "0", 0 );
   b_chatter = gi.cvar( "b_chatter", "1", 0 );
   b_chatter_chance = gi.cvar( "b_chatter_chance", "35", 0 );

   for ( int i = 0; i < MAX_CLIENTS; i++ )
   {
      s_bots[ i ].nativePath = NULL;
      Bot_ResetState( &s_bots[ i ] );
   }
   BotNav_Reset();
}

void Bot_LevelInit( void )
{
   for ( int i = 0; i < MAX_CLIENTS; i++ )
   {
      Bot_ResetState( &s_bots[ i ] );
   }
   BotNav_Reset();
   s_levelStartTime = level.time;
   s_nextAutoManageTime = level.time + 1.5f;
   s_liftsReseeded = false;
   s_lastCombatTime = -100.0f;
   s_recentChatPos = 0;
   s_recentChatCount = 0;
}

void Bot_LevelShutdown( void )
{
   // Clear pointers before G_LevelShutdown deletes all active entities
   for ( int i = 0; i < MAX_CLIENTS; i++ )
   {
      Bot_ResetState( &s_bots[ i ] );
   }
   BotNav_Reset();
}


void Bot_RunFrame( void )
{
   if ( !deathmatch->value )
      return;

   if ( !s_waypointsSeeded && level.framenum > 2 )
   {
      BotNav_SeedFromMap();
   }
   else if ( s_waypointsSeeded && !s_liftsReseeded && level.time >= s_levelStartTime + 3.5f )
   {
      s_liftsReseeded = true;
      BotNav_SeedLifts();
   }

   BotNav_RecordBreadcrumbs();

   // Auto-manage bot count to match b_number cvar
   if ( b_number && level.time >= s_nextAutoManageTime && !level.intermissiontime )
   {
      s_nextAutoManageTime = level.time + 1.0f;

      int desired = ( int )b_number->value;
      if ( desired < 0 ) desired = 0;

      // Count humans so we never try to exceed maxclients
      int humans = 0;
      for ( int i = 0; i < game.maxclients; i++ )
      {
         edict_t *ed = &g_edicts[ i + 1 ];
         if ( ed->inuse && !Bot_IsBot( ed ) )
            humans++;
      }
      int maxBots = game.maxclients - humans;
      if ( maxBots < 0 ) maxBots = 0;
      if ( desired > maxBots ) desired = maxBots;

      int active = Bot_CountActive();
      if ( active < desired )
      {
         Bot_Spawn( NULL, -1.0f );
      }
      else if ( active > desired )
      {
         Bot_RemoveByName( NULL );
      }
   }

   // Think & move each active bot via G_ClientThink
   for ( int i = 0; i < MAX_CLIENTS; i++ )
   {
      BotState *bot = &s_bots[ i ];
      if ( !bot->active )
         continue;

      edict_t *ent = bot->edict;
      if ( !ent || !ent->inuse || !ent->entity || !ent->entity->isSubclassOf( Player ) )
      {
         Bot_ResetState( bot );
         continue;
      }

      Player *pl = ( Player * )ent->entity;

      // Trash talk triggers: kills (score went up) and deaths (just died)
      if ( ent->client && !level.intermissiontime )
      {
         int score = ent->client->resp.score;
         qboolean dead = ( pl->deadflag != DEAD_NO );
         if ( score > bot->lastScore && !dead )
            Bot_QueueChat( bot, BOT_CHAT_KILL, 1.0f );
         if ( dead && !bot->wasDead )
            Bot_QueueChat( bot, BOT_CHAT_DEATH, 0.8f );
         bot->lastScore = score;
         bot->wasDead = dead;

         // Idle chatter while alive, wandering, and not fighting
         if ( !dead && level.time >= bot->nextIdleChatRollTime )
         {
            bot->nextIdleChatRollTime = level.time + 12.0f + Bot_Rand01() * 10.0f;
            qboolean fighting = bot->enemy && ( level.time - bot->lastEnemySeenTime ) < 3.0f;
            if ( !fighting )
               Bot_QueueChat( bot, BOT_CHAT_IDLE, 0.5f );
         }
      }
      Bot_ProcessChat( bot );

      usercmd_t ucmd;
      Bot_BuildUserCmd( bot, pl, &ucmd );
      G_ClientThink( ent, &ucmd );
   }
}

//-----------------------------------------------------------------------------
// Server & Client Commands
//-----------------------------------------------------------------------------
qboolean Bot_ServerCommand( const char *cmd )
{
   if ( !cmd )
      return false;

   if ( !Q_stricmp( cmd, "bot" ) )
   {
      const char *name = ( gi.argc() >= 3 ) ? gi.argv( 2 ) : NULL;
      float sk = ( gi.argc() >= 4 ) ? ( float )atof( gi.argv( 3 ) ) : -1.0f;
      if ( Bot_Spawn( name, sk ) && b_number )
      {
         int active = Bot_CountActive();
         if ( ( int )b_number->value < active )
            gi.cvar_set( "b_number", va( "%d", active ) );
      }
      return true;
   }

   if ( !Q_stricmp( cmd, "botkill" ) )
   {
      const char *arg = ( gi.argc() >= 3 ) ? gi.argv( 2 ) : NULL;
      Bot_RemoveByName( arg );
      if ( b_number )
      {
         gi.cvar_set( "b_number", va( "%d", Bot_CountActive() ) );
      }
      return true;
   }

   if ( !Q_stricmp( cmd, "botlist" ) )
   {
      Bot_List( NULL );
      return true;
   }

   if ( !Q_stricmp( cmd, "b_number" ) )
   {
      if ( gi.argc() >= 3 )
         gi.cvar_set( "b_number", gi.argv( 2 ) );
      gi.dprintf( "b_number = %s\n", b_number ? b_number->string : "0" );
      return true;
   }

   if ( !Q_stricmp( cmd, "b_skill" ) )
   {
      if ( gi.argc() >= 3 )
         gi.cvar_set( "b_skill", gi.argv( 2 ) );
      gi.dprintf( "b_skill = %s\n", b_skill ? b_skill->string : "2" );
      return true;
   }

   if ( !Q_stricmp( cmd, "b_chatter" ) )
   {
      if ( gi.argc() >= 3 )
         gi.cvar_set( "b_chatter", gi.argv( 2 ) );
      gi.dprintf( "b_chatter = %s\n", b_chatter ? b_chatter->string : "1" );
      return true;
   }

   if ( !Q_stricmp( cmd, "b_chatter_chance" ) )
   {
      if ( gi.argc() >= 3 )
         gi.cvar_set( "b_chatter_chance", gi.argv( 2 ) );
      gi.dprintf( "b_chatter_chance = %s\n", b_chatter_chance ? b_chatter_chance->string : "35" );
      return true;
   }

   return false;
}

qboolean Bot_ClientCommand( edict_t *ent, const char *cmd )
{
   if ( !cmd || !ent )
      return false;

   if ( !Q_stricmp( cmd, "bot" ) )
   {
      const char *name = ( gi.argc() >= 2 ) ? gi.argv( 1 ) : NULL;
      float sk = ( gi.argc() >= 3 ) ? ( float )atof( gi.argv( 2 ) ) : -1.0f;
      if ( Bot_Spawn( name, sk ) && b_number )
      {
         int active = Bot_CountActive();
         if ( ( int )b_number->value < active )
            gi.cvar_set( "b_number", va( "%d", active ) );
      }
      return true;
   }

   if ( !Q_stricmp( cmd, "botkill" ) )
   {
      const char *arg = ( gi.argc() >= 2 ) ? gi.argv( 1 ) : NULL;
      Bot_RemoveByName( arg );
      if ( b_number )
      {
         gi.cvar_set( "b_number", va( "%d", Bot_CountActive() ) );
      }
      return true;
   }

   if ( !Q_stricmp( cmd, "botlist" ) )
   {
      Bot_List( ent );
      return true;
   }

   if ( !Q_stricmp( cmd, "b_chatter" ) || !Q_stricmp( cmd, "b_chatter_chance" ) )
   {
      cvar_t *cv = gi.cvar( cmd, "", 0 );
      if ( gi.argc() >= 2 && cv )
         gi.cvar_set( cmd, gi.argv( 1 ) );
      gi.cprintf( ent, PRINT_HIGH, "%s = %s\n", cmd, cv ? cv->string : "" );
      return true;
   }

   return false;
}
