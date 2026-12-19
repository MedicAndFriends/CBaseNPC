#include "extension.h"
#include "cbasenpc_internal.h"
#include "cbasenpc_behavior.h"
#include "pluginentityfactory.h"
#include "sourcesdk/baseentity.h"
#include "sourcesdk/tf_gamerules.h"
#include "NextBot/Path/NextBotPathFollow.h"
#include <bspflags.h>
#include <ai_activity.h>
#include <util.h>
#include <cstdlib>
#include <cstring>

// CBaseEntity/any class with a vtable (npc destruction)
#ifdef __linux__
static constexpr int kNPCDestructorSlot = 1;
SH_DECL_MANUALHOOK0_void(CBaseNPC_Dtor, kNPCDestructorSlot, 0, 0);
#else
static constexpr int kNPCDestructorSlot = 0;
SH_DECL_MANUALHOOK1_void(CBaseNPC_Dtor, kNPCDestructorSlot, 0, 0, unsigned int);
#endif

// Slots that CBaseNPC patches directly on the shared NPC vtable. Other
// extensions (SDKHooks' SDKHook_Spawn / SDKHook_OnTakeDamage /
// SDKHook_OnTakeDamageAlive) install their own per-entity SourceHook hooks on
// these same slots. Pinning them keeps the vfnptr record alive for the lifetime
// of the vtable, so it can never be destroyed and then re-created from a slot
// that still holds a dispatcher. Offsets are set in PinSharedNPCVTableSlots.
SH_DECL_MANUALHOOK0_void(NPCShared_Spawn, 0, 0, 0);
SH_DECL_MANUALHOOK1(NPCShared_OnTakeDamage, 0, 0, 0, int, const CTakeDamageInfo&);
SH_DECL_MANUALHOOK1(NPCShared_OnTakeDamage_Alive, 0, 0, 0, int, const CTakeDamageInfo&);

static void Hook_SharedSpawn()
{
	RETURN_META(MRES_IGNORED);
}

static int Hook_SharedOnTakeDamage(const CTakeDamageInfo& info)
{
	RETURN_META_VALUE(MRES_IGNORED, 0);
}

static int Hook_SharedOnTakeDamage_Alive(const CTakeDamageInfo& info)
{
	RETURN_META_VALUE(MRES_IGNORED, 0);
}

// Must run AFTER the VCall::Replace calls in Create_Extra. If it ran first,
// Replace would overwrite the pinning dispatcher and hand it back as
// mOriginalSpawn, which is the recursion this is meant to prevent.
static void PinSharedNPCVTableSlots(void** vtable)
{
	static bool s_pinned = false;
	if (s_pinned)
		return;
	s_pinned = true;

	SH_MANUALHOOK_RECONFIGURE(NPCShared_Spawn,
		CBaseEntity::vSpawn.GetVTableOffset(), 0, 0);
	SH_MANUALHOOK_RECONFIGURE(NPCShared_OnTakeDamage,
		CBaseEntity::vOnTakeDamage.GetVTableOffset(), 0, 0);
	SH_MANUALHOOK_RECONFIGURE(NPCShared_OnTakeDamage_Alive,
		CBaseCombatCharacter::vOnTakeDamage_Alive.GetVTableOffset(), 0, 0);

	if (!SH_ADD_MANUALDVPHOOK(NPCShared_Spawn, vtable,
			SH_STATIC(&Hook_SharedSpawn), false))
		g_pSM->LogError(myself, "Failed to pin shared base_npc Spawn slot");

	if (!SH_ADD_MANUALDVPHOOK(NPCShared_OnTakeDamage, vtable,
			SH_STATIC(&Hook_SharedOnTakeDamage), false))
		g_pSM->LogError(myself, "Failed to pin shared base_npc OnTakeDamage slot");

	if (!SH_ADD_MANUALDVPHOOK(NPCShared_OnTakeDamage_Alive, vtable,
			SH_STATIC(&Hook_SharedOnTakeDamage_Alive), false))
		g_pSM->LogError(myself, "Failed to pin shared base_npc OnTakeDamage_Alive slot");
}

// A pristine copy of the shared NPC vtable, taken once the table is fully set
// up but before any dispatcher is installed on it, plus a record of which slots
// SourceHook has been seen managing.
static void** s_cleanNPCVTable = nullptr;
static bool* s_slotEverTracked = nullptr;
static bool* s_slotReported = nullptr;
static bool* s_slotBadOrigReported = nullptr;

static void SnapshotSharedNPCVTable(void** vtable, int entries)
{
	if (s_cleanNPCVTable || entries <= 0)
		return;

	s_cleanNPCVTable = reinterpret_cast<void**>(std::malloc(sizeof(void*) * entries));
	s_slotEverTracked = reinterpret_cast<bool*>(std::calloc(entries, sizeof(bool)));
	s_slotReported = reinterpret_cast<bool*>(std::calloc(entries, sizeof(bool)));
	s_slotBadOrigReported = reinterpret_cast<bool*>(std::calloc(entries, sizeof(bool)));
	if (!s_cleanNPCVTable || !s_slotEverTracked || !s_slotReported || !s_slotBadOrigReported)
	{
		std::free(s_cleanNPCVTable);
		std::free(s_slotEverTracked);
		std::free(s_slotReported);
		std::free(s_slotBadOrigReported);
		s_cleanNPCVTable = nullptr;
		s_slotEverTracked = nullptr;
		s_slotReported = nullptr;
		s_slotBadOrigReported = nullptr;
		g_pSM->LogError(myself, "Failed to snapshot the shared base_npc vtable");
		return;
	}
	std::memcpy(s_cleanNPCVTable, vtable, sizeof(void*) * entries);
}

// The shared NPC vtable outlives every NPC, so a hook removed without
// restoring its slot leaves a dispatcher behind in a table that is still in
// use. The next hook on that slot then records the dispatcher as the slot's
// own "original", and calling the original re-enters the dispatcher forever.
//
// Run this on every NPC creation, before PostConstructor lets plugins hook the
// entity, so the table is observed before anything new touches it.
//
// This pass REPORTS ONLY and writes nothing. Restoring a slot proved unsafe in
// practice: GetOrigVfnPtrEntry cannot see DHooks/DynamicHooks, which patches
// vtables directly, so a slot it owns can look like an abandoned SourceHook
// slot. On a live server this pass rewrote ShouldTransmit and
// UpdateTransmitState -- both hooked by SF2 through DHooks -- which disturbs
// entity transmission.
//
// The crash fix does not depend on this pass. Pinning keeps a live vfnptr
// record on every slot CBaseNPC owns, so none of them can be destroyed and
// re-created from a slot that still holds a dispatcher. This pass exists to
// surface any slot the pins do not cover.
static void RepairSharedNPCVTable(void** vtable, int entries)
{
	if (!s_cleanNPCVTable || !s_slotEverTracked || !s_slotReported || !s_slotBadOrigReported)
		return;

	for (int slot = 0; slot < entries; ++slot)
	{
		void* tracked = SH_GLOB_SHPTR->GetOrigVfnPtrEntry(vtable + slot);
		if (tracked)
		{
			// SourceHook is managing this slot right now; remember that, so a
			// dispatcher it leaves behind later can be recognised as stale.
			s_slotEverTracked[slot] = true;

			// If what SourceHook believes is the original no longer matches the
			// clean table, it has already adopted a dispatcher and this slot
			// will recurse. Report it once: a slot CBaseNPC owns should be
			// pinned, so this firing means a pin is missing or ineffective.
			if (tracked != s_cleanNPCVTable[slot] && !s_slotBadOrigReported[slot])
			{
				s_slotBadOrigReported[slot] = true;
				g_pSM->LogError(myself,
					"Shared base_npc vtable slot %d has a bad orig entry (%p, expected %p)",
					slot, tracked, s_cleanNPCVTable[slot]);
			}
			continue;
		}

		if (vtable[slot] == s_cleanNPCVTable[slot])
			continue;

		// Never seen under SourceHook, so this belongs to something else.
		if (!s_slotEverTracked[slot])
			continue;

		// SourceHook has managed this slot before but no longer does, and the
		// slot still differs from the clean table. That is either an abandoned
		// dispatcher or another hooking library's patch, and the two cannot be
		// told apart from here, so report it once and leave the slot alone.
		if (!s_slotReported[slot])
		{
			s_slotReported[slot] = true;
			g_pSM->LogMessage(myself,
				"Stale entry in shared base_npc vtable slot %d (%p, clean %p) - not modified",
				slot, vtable[slot], s_cleanNPCVTable[slot]);
		}
	}
}

// INextBotEventResponder
SH_DECL_HOOK0_void(INextBotComponent, Update, SH_NOATTRIB, 0);

// INextBot
SH_DECL_HOOK0(INextBot, GetIntentionInterface, const, 0, IIntention*);
SH_DECL_HOOK0(INextBot, GetLocomotionInterface, const, 0, ILocomotion*);
SH_DECL_HOOK0(INextBot, GetBodyInterface, const, 0, IBody*);

// IBody
SH_DECL_HOOK2(IBody, StartActivity, SH_NOATTRIB, 0, bool, Activity, unsigned int);
SH_DECL_HOOK0(IBody, GetHullWidth, const, 0, float);
SH_DECL_HOOK0(IBody, GetHullHeight, const, 0, float);
SH_DECL_HOOK0(IBody, GetStandHullHeight, const, 0, float);
SH_DECL_HOOK0(IBody, GetCrouchHullHeight, const, 0, float);
SH_DECL_HOOK0(IBody, GetHullMins, const, 0, const Vector&);
SH_DECL_HOOK0(IBody, GetHullMaxs, const, 0, const Vector&);
SH_DECL_HOOK0(IBody, GetSolidMask, const, 0, unsigned int);

CBaseNPCFactory* g_pBaseNPCFactory = nullptr;
void** CBaseNPC_Entity::vtable = nullptr;
MCall<void> CBaseNPC_Entity::mOriginalSpawn;
MCall<int, const CTakeDamageInfo&> CBaseNPC_Entity::mOriginalOnTakeDamage;
MCall<int, const CTakeDamageInfo&> CBaseNPC_Entity::mOriginalOnTakeDamage_Alive;

CBaseNPCFactory::CBaseNPCFactory()
: CustomFactory("base_npc", &NextBotCombatCharacter::NextBotCombatCharacter_Ctor)
{
}

CBaseNPCFactory::~CBaseNPCFactory()
{
}

void CBaseNPCFactory::Create_Extra(CBaseEntity* ent)
{
	// Replace the vtable with ours
	if (CBaseNPC_Entity::vtable == nullptr)
	{
		CBaseNPC_Entity::vtable = vtable_dup(ent, NextBotCombatCharacter::vtable_entries);

		// SourceHook tracks the address of each hooked vtable slot. A dispatcher
		// copied from the native table cannot serve as the clone's original.
		// Repair every slot rather than a whitelist: any slot already hooked on
		// the native table has had a dispatcher copied into the clone.
		void** nativeVTable = *reinterpret_cast<void***>(ent);
		for (int slot = 0; slot < NextBotCombatCharacter::vtable_entries; ++slot)
		{
			if (void* original = SH_GLOB_SHPTR->GetOrigVfnPtrEntry(nativeVTable + slot))
				CBaseNPC_Entity::vtable[slot] = original;
		}

		void* original = nullptr;
		original = CBaseEntity::vSpawn.Replace(CBaseNPC_Entity::vtable, &CBaseNPC_Entity::BotSpawn);
		CBaseNPC_Entity::mOriginalSpawn.Init(original);
		original = CBaseEntity::vOnTakeDamage.Replace(CBaseNPC_Entity::vtable, &CBaseNPC_Entity::OnTakeDamage);
		CBaseNPC_Entity::mOriginalOnTakeDamage.Init(original);
		original = CBaseCombatCharacter::vOnTakeDamage_Alive.Replace(CBaseNPC_Entity::vtable, &CBaseNPC_Entity::OnTakeDamage_Alive);
		CBaseNPC_Entity::mOriginalOnTakeDamage_Alive.Init(original);

		// Record the clean table before anything installs a dispatcher on it.
		SnapshotSharedNPCVTable(CBaseNPC_Entity::vtable, NextBotCombatCharacter::vtable_entries);

		// Keep these slots' vfnptr records alive for the lifetime of the vtable.
		PinSharedNPCVTableSlots(CBaseNPC_Entity::vtable);
	}
	g_pPluginEntityFactories->InstallSharedNPCHooks(CBaseNPC_Entity::vtable);

	// Every NPC creation, while no plugin has hooked this entity yet.
	RepairSharedNPCVTable(CBaseNPC_Entity::vtable, NextBotCombatCharacter::vtable_entries);

	vtable_replace(ent, CBaseNPC_Entity::vtable);
	new (((CBaseNPC_Entity*)ent)->GetNPC()) CBaseNPC_Entity::CBaseNPC((NextBotCombatCharacter*)ent);
}

void CBaseNPCFactory::Create_PostConstructor(CBaseEntity* ent)
{
	((CBaseNPC_Entity*)ent)->GetNPC()->SetEntity(ent);
}

size_t CBaseNPCFactory::GetEntitySize()
{
	return sizeof(CBaseNPC_Entity::CBaseNPC) + NextBotCombatCharacter::size_of;
}

CBaseNPC_Entity::CBaseNPC::CBaseNPC(NextBotCombatCharacter* ent) : CExtNPC()
{
	INextBot* bot = ent->MyNextBotPointer();
	m_pMover = CBaseNPC_Locomotion::New(bot);
	m_pBody = new CBaseNPC_Body(bot);
	m_type[0] = '\0';
	m_hookids.push_back(SH_ADD_HOOK(INextBot, GetLocomotionInterface, bot, SH_MEMBER(this, &CBaseNPC_Entity::CBaseNPC::Hook_GetLocomotionInterface), false));
	m_hookids.push_back(SH_ADD_HOOK(INextBot, GetBodyInterface, bot, SH_MEMBER(this, &CBaseNPC_Entity::CBaseNPC::Hook_GetBodyInterface), false));
	if (!g_pPluginEntityFactories->HasSharedNPCDestructorHook(ent))
		m_hookids.push_back(SH_ADD_MANUALHOOK(CBaseNPC_Dtor, ent, SH_STATIC(&CBaseNPC_Entity::Hook_Destructor), false));
}

CBaseNPC_Entity::CBaseNPC::~CBaseNPC()
{
	m_pMover->Destroy();

	delete m_pMover;
	delete m_pBody;

	for (auto it = m_hookids.begin(); it != m_hookids.end(); it++)
	{
		SH_REMOVE_HOOK_ID((*it));
	}
}

ILocomotion* CBaseNPC_Entity::CBaseNPC::Hook_GetLocomotionInterface(void) const
{
	RETURN_META_VALUE(MRES_SUPERCEDE, m_pMover);
}

IBody* CBaseNPC_Entity::CBaseNPC::Hook_GetBodyInterface(void) const
{
	RETURN_META_VALUE(MRES_SUPERCEDE, m_pBody);
}

int CBaseNPC_Entity::InstallSharedDestructorHook()
{
	return SH_ADD_MANUALDVPHOOK(CBaseNPC_Dtor, vtable, SH_STATIC(&CBaseNPC_Entity::Hook_Destructor), false);
}

#ifdef __linux__
void CBaseNPC_Entity::Hook_Destructor( void )
#else
// MSVC uses helper function in vtable instead of the destructor
void CBaseNPC_Entity::Hook_Destructor( unsigned int flags )
#endif
{
	META_IFACEPTR(CBaseNPC_Entity)->BotDestroy();
	RETURN_META( MRES_IGNORED );
}

void CBaseNPC_Entity::BotDestroy(void)
{
	// End plugin actions while the NPC's body and locomotion are still available.
	g_pPluginEntityFactories->NotifyEntityDestruction(this);

	CBaseNPC* npc = this->GetNPC();
	npc->~CBaseNPC();
}

void CBaseNPC_Entity::BotSpawn(void)
{
	CBaseNPC* npc = this->GetNPC();
	mOriginalSpawn(this);

	SetThink(&CBaseNPC_Entity::BotThink);
	SetNextThink(gpGlobals->curtime);
}

void CBaseNPC_Entity::BotThink(void)
{
	INextBot* bot = MyNextBotPointer();

	UpdateLastKnownArea();
	bot->Update();

	SetNextThink(gpGlobals->curtime + 0.06);
}

int CBaseNPC_Entity::OnTakeDamage(const CTakeDamageInfo& info)
{
	CTakeDamageInfo newInfo = info;
	if (TFGameRules())
	{
		TFGameRules()->ApplyOnDamageModifyRules(newInfo, this, true);
	}
	return mOriginalOnTakeDamage(this, newInfo);
}

int CBaseNPC_Entity::OnTakeDamage_Alive(const CTakeDamageInfo& info)
{
	CTakeDamageInfo newInfo = info;
	if (TFGameRules())
	{
		CTFGameRules::DamageModifyExtras_t outParams;
		newInfo.SetDamage(TFGameRules()->ApplyOnDamageAliveModifyRules(info, this, outParams));
	}
	return mOriginalOnTakeDamage_Alive(this, newInfo);
}

CBaseNPC_Entity::CBaseNPC* CBaseNPC_Entity::GetNPC(void)
{
	return (CBaseNPC_Entity::CBaseNPC*)(((uint8_t*)this) + g_pBaseNPCFactory->GetEntitySize() - sizeof(CBaseNPC_Entity::CBaseNPC));
}

void CBaseNPC_Entity::DebugConColorMsg( NextBotDebugType debugType, const Color &color, const char *fmt, ... )
{ 
	va_list argptr;
	va_start(argptr, fmt);
	MyNextBotPointer()->DebugConColorMsg( debugType, color, fmt, argptr); 
	va_end(argptr);
}

// ============================================
// IBody Hooks
// ============================================

CBaseNPC_Body::CBaseNPC_Body(INextBot* bot) : IBody(bot)
{
	this->m_vecBodyMins = Vector(-10.0, -10.0, 0.0);
	this->m_vecBodyMaxs = Vector(10.0, 10.0, 90.0);
}

void CBaseNPC_Body::Update()
{
	// VPROF_ENTER_SCOPE("CBaseNPC_Body::Update");
	CBaseCombatCharacter* entity = GetBot()->GetEntity();
	entity->DispatchAnimEvents(entity);
	entity->StudioFrameAdvance();
	// VPROF_EXIT_SCOPE();
}

bool CBaseNPC_Body::StartActivity(Activity aAct, unsigned int iFlags)
{
	return true;
}

float CBaseNPC_Body::GetHullWidth() const
{
	float flWidth = m_vecBodyMaxs.x;
	if (flWidth < m_vecBodyMaxs.y) flWidth = m_vecBodyMaxs.y;

	return flWidth * 2.0;
}

float CBaseNPC_Body::GetHullHeight() const
{
	return m_vecBodyMaxs.z;
}

float CBaseNPC_Body::GetStandHullHeight() const
{
	return m_vecBodyMaxs.z;
}

float CBaseNPC_Body::GetCrouchHullHeight() const
{
	return m_vecBodyMaxs.z / 2;
}

const Vector& CBaseNPC_Body::GetHullMins() const
{
	return m_vecBodyMins;
}

const Vector& CBaseNPC_Body::GetHullMaxs() const
{
	return m_vecBodyMaxs;
}

unsigned int CBaseNPC_Body::GetSolidMask() const
{
	return (MASK_NPCSOLID | MASK_PLAYERSOLID);
}
