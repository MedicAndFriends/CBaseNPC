#ifndef CBASENPC_INTERNAL_H_SHARED
#define CBASENPC_INTERNAL_H_SHARED

#include <vector>
#include <utlvector.h>
#include <map>
#include <stack>

#include "shared/cbasenpc.h"
#include "extension.h"
#include "sourcesdk/customfactory.h"
#include "cbasenpc_locomotion.h"

class CBaseNPC_Entity;

// ======================
// CBaseNPC for plugins
// ======================

class CBaseNPC_Body : public IBody
{
public:
	CBaseNPC_Body(INextBot* bot);

	virtual void Update() override final;
	virtual bool StartActivity(Activity aAct, unsigned int iFlags) override final;
	virtual float GetHullWidth() const override final;
	virtual float GetHullHeight() const override final;
	virtual float GetStandHullHeight() const override final;
	virtual float GetCrouchHullHeight() const override final;
	virtual const Vector& GetHullMins() const override final;
	virtual const Vector& GetHullMaxs() const override final;
	virtual unsigned int GetSolidMask() const override final;

	Vector m_vecBodyMins;
	Vector m_vecBodyMaxs;
};

class NextBotCombatCharacter;
class CBaseNPCPluginActionFactory;
class CBaseNPCIntention;

class CBaseNPC_Entity : public NextBotCombatCharacter
{
public:
	class CBaseNPC : public CExtNPC
	{
	public:
		CBaseNPC(NextBotCombatCharacter* ent);
		~CBaseNPC();

		std::vector<int> m_hookids;
		CBaseNPC_Locomotion* m_pMover;
		CBaseNPC_Body* m_pBody;
		char m_type[64];

		void Hook_Spawn(void);
		ILocomotion* Hook_GetLocomotionInterface(void) const;
		IBody* Hook_GetBodyInterface(void) const;
	};

	CBaseNPC_Entity::CBaseNPC* GetNPC(void);
	void BotThink(void);
	void BotSpawn(void);
	static int InstallNPCDestructorHook(void** vtable);
#ifdef __linux__
	static void Hook_Destructor( void );
#else
	static void Hook_Destructor( unsigned int flags );
#endif
	void BotDestroy(void);
	int OnTakeDamage(const CTakeDamageInfo& info);
	int OnTakeDamage_Alive(const CTakeDamageInfo& info);

	// Debugging for Behavior
	bool IsDebugging(unsigned int type) { return MyNextBotPointer()->IsDebugging(type); }
	const char* GetDebugIdentifier() { return MyNextBotPointer()->GetDebugIdentifier(); }
	void DebugConColorMsg( NextBotDebugType debugType, const Color &color, const char *fmt, ... );
	void DisplayDebugText( const char *text ) { MyNextBotPointer()->DisplayDebugText( text ); };

	static MCall<void> mOriginalSpawn;
	static MCall<int, const CTakeDamageInfo&> mOriginalOnTakeDamage;
	static MCall<int, const CTakeDamageInfo&> mOriginalOnTakeDamage_Alive;
};

class CBaseNPCFactory : public CustomFactory
{
public:
	CBaseNPCFactory();
	virtual ~CBaseNPCFactory();
	virtual size_t GetEntitySize() override final;
	virtual void Create_Extra(CBaseEntity* ent) override final;
	virtual void Create_PostConstructor(CBaseEntity* ent) override final;

	static void RetireEntityVTable(CBaseEntity* entity);

private:
	static void CleanupRetiredVTables(bool simulating);
	static bool s_bOriginalCallsInitialized;
	static bool s_bFrameHookInstalled;
	static std::map<CBaseEntity*, void**> s_EntityVTables;
	// Awaiting hook removal on the next game frame.
	static std::vector<void**> s_RetiredVTables;
	// Hooks removed, memory intentionally held until unload. See
	// CleanupRetiredVTables for why these are not freed when the NPC dies.
	static std::vector<void**> s_RetainedVTables;
};

extern CBaseNPCFactory* g_pBaseNPCFactory;

#endif
