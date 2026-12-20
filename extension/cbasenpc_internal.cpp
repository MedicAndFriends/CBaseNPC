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

// CBaseEntity/any class with a vtable (npc destruction)
#ifdef __linux__
static constexpr int kNPCDestructorSlot = 1;
SH_DECL_MANUALHOOK0_void(CBaseNPC_Dtor, kNPCDestructorSlot, 0, 0);
#else
static constexpr int kNPCDestructorSlot = 0;
SH_DECL_MANUALHOOK1_void(CBaseNPC_Dtor, kNPCDestructorSlot, 0, 0, unsigned int);
#endif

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
MCall<void> CBaseNPC_Entity::mOriginalSpawn;
MCall<int, const CTakeDamageInfo&> CBaseNPC_Entity::mOriginalOnTakeDamage;
MCall<int, const CTakeDamageInfo&> CBaseNPC_Entity::mOriginalOnTakeDamage_Alive;
bool CBaseNPCFactory::s_bOriginalCallsInitialized = false;
bool CBaseNPCFactory::s_bFrameHookInstalled = false;
std::map<CBaseEntity*, void**> CBaseNPCFactory::s_EntityVTables;
std::vector<void**> CBaseNPCFactory::s_RetiredVTables;
std::vector<void**> CBaseNPCFactory::s_RetainedVTables;

// The originals captured from the first NPC's table. The MCall objects are
// static and initialised exactly once, so if a later table ever yields a
// different original then every NPC built since the first has been calling the
// wrong code. Checking costs three comparisons per NPC and turns a silent,
// session-long misbehaviour into one log line.
static void* s_capturedOriginals[3] = { nullptr, nullptr, nullptr };
static bool s_bOriginalMismatchReported = false;

static void CaptureOrCheckOriginal(int index, const char* name, void* original)
{
	if (!s_capturedOriginals[index])
	{
		s_capturedOriginals[index] = original;
		return;
	}

	if (s_capturedOriginals[index] == original || s_bOriginalMismatchReported)
		return;

	s_bOriginalMismatchReported = true;
	g_pSM->LogError(myself,
		"base_npc %s original changed between NPCs (%p, first saw %p) - a hook "
		"dispatcher has been captured as an original",
		name, original, s_capturedOriginals[index]);
}

CBaseNPCFactory::CBaseNPCFactory()
: CustomFactory("base_npc", &NextBotCombatCharacter::NextBotCombatCharacter_Ctor)
{
}

CBaseNPCFactory::~CBaseNPCFactory()
{
	if (g_pSM)
		g_pSM->RemoveGameFrameHook(&CBaseNPCFactory::CleanupRetiredVTables);
	s_bFrameHookInstalled = false;

	for (void** vtable : s_RetiredVTables)
	{
		// CPluginEntityFactories::SDK_OnUnload already drops its hook ids before
		// the factory is deleted, and RemoveNPCHooks is idempotent, so in the
		// normal shutdown order this is a no-op. It matters if the order changes.
		if (g_pPluginEntityFactories)
			g_pPluginEntityFactories->RemoveNPCHooks(vtable);
		vtable_free(vtable);
	}
	s_RetiredVTables.clear();

	// Tables held for the lifetime of the session (see CleanupRetiredVTables).
	// The extension is going away, so nothing can reference them any more.
	for (void** vtable : s_RetainedVTables)
	{
		vtable_free(vtable);
	}
	s_RetainedVTables.clear();

	// Tables belonging to NPCs that are still alive are deliberately not freed:
	// those entities still point at them. The allocation goes with the process.
	s_EntityVTables.clear();
}

void CBaseNPCFactory::Create_Extra(CBaseEntity* ent)
{
	// An entity pointer can be reused by the allocator. If a previous NPC at this
	// address never reached RetireEntityVTable, retire its table now rather than
	// dropping the only reference to it when the map entry is overwritten below.
	RetireEntityVTable(ent);

	// Give each NPC its own table so per-entity SDKHooks do not share one hook chain.
	void** vtable = vtable_dup(ent, NextBotCombatCharacter::vtable_entries);
	if (!vtable)
	{
		// Out of memory. Leave the entity on the native table rather than write
		// through a null one: this NPC will be unpatched, but the server lives.
		g_pSM->LogError(myself, "Failed to allocate a vtable for a new base_npc");
		new (((CBaseNPC_Entity*)ent)->GetNPC()) CBaseNPC_Entity::CBaseNPC((NextBotCombatCharacter*)ent);
		return;
	}

	// A SourceHook dispatcher copied out of the source table cannot serve as the
	// original implementation on the new table: the next hook installed on that
	// slot records the dispatcher as its own original and then calls itself for
	// ever. Ask SourceHook for the real function, on every slot.
	//
	// This replaces a three-slot whitelist of GetDataDescMap, UpdateOnRemove and
	// the destructor. That whitelist left Spawn, OnTakeDamage and
	// OnTakeDamage_Alive unguarded, which matters more than it appears: the MCall
	// originals below are captured from the first NPC and then reused for the
	// whole session. It also left ShouldTransmit, UpdateTransmitState, Think and
	// TraceAttack exposed - the four slots observed recursing on a live server.
	void** nativeVTable = *reinterpret_cast<void***>(ent);
	for (int slot = 0; slot < NextBotCombatCharacter::vtable_entries; ++slot)
	{
		if (void* original = SH_GLOB_SHPTR->GetOrigVfnPtrEntry(nativeVTable + slot))
			vtable[slot] = original;
	}

	void* original = CBaseEntity::vSpawn.Replace(vtable, &CBaseNPC_Entity::BotSpawn);
	CaptureOrCheckOriginal(0, "Spawn", original);
	if (!s_bOriginalCallsInitialized)
		CBaseNPC_Entity::mOriginalSpawn.Init(original);

	original = CBaseEntity::vOnTakeDamage.Replace(vtable, &CBaseNPC_Entity::OnTakeDamage);
	CaptureOrCheckOriginal(1, "OnTakeDamage", original);
	if (!s_bOriginalCallsInitialized)
		CBaseNPC_Entity::mOriginalOnTakeDamage.Init(original);

	original = CBaseCombatCharacter::vOnTakeDamage_Alive.Replace(vtable, &CBaseNPC_Entity::OnTakeDamage_Alive);
	CaptureOrCheckOriginal(2, "OnTakeDamage_Alive", original);
	if (!s_bOriginalCallsInitialized)
		CBaseNPC_Entity::mOriginalOnTakeDamage_Alive.Init(original);

	s_bOriginalCallsInitialized = true;
	g_pPluginEntityFactories->InstallNPCHooks(vtable);
	s_EntityVTables[ent] = vtable;
	vtable_replace(ent, vtable);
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
	if (!g_pPluginEntityFactories->HasNPCDestructorHook(ent))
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

int CBaseNPC_Entity::InstallNPCDestructorHook(void** vtable)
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
	CBaseNPCFactory::RetireEntityVTable(this);
}

void CBaseNPCFactory::RetireEntityVTable(CBaseEntity* entity)
{
	auto it = s_EntityVTables.find(entity);
	if (it == s_EntityVTables.end())
		return;

	s_RetiredVTables.push_back(it->second);
	s_EntityVTables.erase(it);

	// Tracked explicitly rather than inferred from the queue length: this can be
	// reached from inside CleanupRetiredVTables, where the queue has just been
	// emptied, and adding the hook a second time there would be wrong.
	if (!s_bFrameHookInstalled && g_pSM)
	{
		g_pSM->AddGameFrameHook(&CBaseNPCFactory::CleanupRetiredVTables);
		s_bFrameHookInstalled = true;
	}
}

void CBaseNPCFactory::CleanupRetiredVTables(bool)
{
	// Take the queue by value. RemoveNPCHooks runs SourceHook teardown, which can
	// retire another table, and that would invalidate an iterator over the live
	// vector.
	std::vector<void**> pending;
	pending.swap(s_RetiredVTables);

	for (void** vtable : pending)
	{
		// Release our own hook ids here rather than on the destructor path.
		// RemoveNPCHooks is idempotent, so a table arriving twice is harmless.
		g_pPluginEntityFactories->RemoveNPCHooks(vtable);

		// The table itself is deliberately not freed. Plugin hooks - SDKHooks,
		// and DHooks vtable hooks, which also run through SourceHook - are keyed
		// to the address of the slot, not to the entity. A Revert() landing after
		// the free writes a saved original into released heap: silent corruption
		// instead of a crash, and far harder to diagnose than the leak.
		//
		// The cost is 1364 bytes per NPC on a 339-entry table, reclaimed at
		// unload. Measured against a live server at roughly 465 NPC creations a
		// day, that is under 1 MB per day - cheaper than the race it removes.
		s_RetainedVTables.push_back(vtable);
	}

	// Only stand down once nothing arrived while we were working.
	if (s_RetiredVTables.empty() && g_pSM)
	{
		g_pSM->RemoveGameFrameHook(&CBaseNPCFactory::CleanupRetiredVTables);
		s_bFrameHookInstalled = false;
	}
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
