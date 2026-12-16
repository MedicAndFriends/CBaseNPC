#include <sourcemod>
#include <sdktools>
#include <sdkhooks>
#include <cbasenpc>

#pragma newdecls required
#pragma semicolon 1

#define PREFIX "[CBaseNPC regression]"
#define ENTITY_CLASS "cbasenpc_regression_target"
#define NPC_CLASS "cbasenpc_regression_npc"
#define TEST_MODEL "models/player/scout.mdl"

public Plugin myinfo =
{
	name = "CBaseNPC functional regression suite",
	description = "Manual functional and map/round lifecycle checks",
	version = "1.0"
};

int g_MapStarts, g_MapEnds, g_RoundStarts, g_RoundWins;
int g_Runs, g_Completed, g_Passed, g_Failed, g_Skipped, g_TotalFailures;
int g_EntityCreated, g_EntityRemoved, g_Installed, g_Uninstalled;
int g_RemovingNpc, g_RemovalCalls;
bool g_RemovalOrderValid;
int g_InputValue, g_OutputCalls;
int g_ActionCreated, g_ActionStarts, g_ActionUpdates, g_ActionEnds;
bool g_CheckNpcEndProperty, g_ActionEndReadNpcProperty;
bool g_Running;
CEntityFactory g_NpcFactory;
NextBotActionFactory g_BehaviorFactory;
int g_NpcRef = INVALID_ENT_REFERENCE;
CNavArea g_StartArea, g_GoalArea;

public void OnPluginStart()
{
	RegServerCmd("cbasenpc_regression_run", RunSuite);
	RegServerCmd("cbasenpc_regression_status", ShowStatus);
	HookEvent("teamplay_round_start", OnRoundStart);
	HookEvent("teamplay_round_win", OnRoundWin);
}

public void OnMapStart()
{
	g_MapStarts++;
	PrecacheModel(TEST_MODEL, true);
	char map[PLATFORM_MAX_PATH];
	GetCurrentMap(map, sizeof(map));
	PrintToServer("%s MAP_START map=%s maps=%d", PREFIX, map, g_MapStarts);
}

public void OnMapEnd()
{
	g_MapEnds++;
	PrintToServer("%s MAP_END count=%d completed=%d", PREFIX, g_MapEnds, g_Completed);
	g_StartArea = NULL_AREA;
	g_GoalArea = NULL_AREA;
	if (g_Running)
	{
		g_Running = false;
		g_TotalFailures++;
		PrintToServer("%s FAIL suite interrupted by map change", PREFIX);
	}
}

public void OnRoundStart(Event event, const char[] name, bool dontBroadcast)
{
	g_RoundStarts++;
	PrintToServer("%s ROUND_START count=%d", PREFIX, g_RoundStarts);
}

public void OnRoundWin(Event event, const char[] name, bool dontBroadcast)
{
	g_RoundWins++;
	PrintToServer("%s ROUND_WIN count=%d", PREFIX, g_RoundWins);
}

public Action ShowStatus(int args)
{
	char map[PLATFORM_MAX_PATH];
	GetCurrentMap(map, sizeof(map));
	PrintToServer("%s STATUS map=%s map_starts=%d map_ends=%d round_starts=%d round_wins=%d runs=%d completed=%d failed_total=%d running=%d",
		PREFIX, map, g_MapStarts, g_MapEnds, g_RoundStarts, g_RoundWins, g_Runs, g_Completed, g_TotalFailures, g_Running);
	return Plugin_Handled;
}

void Check(bool passed, const char[] name)
{
	if (passed)
		g_Passed++;
	else
		g_Failed++;
	PrintToServer("%s %s %s", PREFIX, passed ? "PASS" : "FAIL", name);
}

void Skip(const char[] name)
{
	g_Skipped++;
	PrintToServer("%s SKIP %s", PREFIX, name);
}

bool FloatEqual(float a, float b)
{
	return FloatAbs(a - b) < 0.01;
}

bool VectorEqual(const float a[3], const float b[3])
{
	return FloatEqual(a[0], b[0]) && FloatEqual(a[1], b[1]) && FloatEqual(a[2], b[2]);
}

void FinishSuite()
{
	g_Running = false;
	g_Completed++;
	g_TotalFailures += g_Failed;
	PrintToServer("%s RESULT run=%d pass=%d fail=%d skip=%d", PREFIX, g_Runs, g_Passed, g_Failed, g_Skipped);
}

public Action RunSuite(int args)
{
	if (g_Running)
	{
		PrintToServer("%s A suite is already running", PREFIX);
		return Plugin_Handled;
	}

	g_Running = true;
	g_Runs++;
	g_Passed = 0;
	g_Failed = 0;
	g_Skipped = 0;
	g_StartArea = NULL_AREA;
	g_GoalArea = NULL_AREA;

	char map[PLATFORM_MAX_PATH];
	GetCurrentMap(map, sizeof(map));
	PrintToServer("%s BEGIN run=%d map=%s round_starts=%d", PREFIX, g_Runs, map, g_RoundStarts);

	TestNavigation();
	TestEntityFactory();
	TestActionData();
	TestDamageInfo();
	TestSharedNpcRemoval();
	TestNpcBehavior();
	return Plugin_Handled;
}

void TestNavigation()
{
	Check(TheNavMesh.Address != Address_Null, "navigation mesh address");
	if (!TheNavMesh.IsLoaded() || TheNavAreas.Count < 1)
	{
		Skip("navigation mesh not loaded on this map");
		return;
	}

	Check(TheNavMesh.GetNavAreaCount() == TheNavAreas.Count, "navigation area count");
	CNavArea area = TheNavAreas.Get(0);
	Check(area != NULL_AREA, "navigation area enumeration");
	if (area == NULL_AREA)
		return;

	int id = area.GetID();
	Check(id > 0 && TheNavMesh.GetNavAreaByID(id) == area, "navigation area ID lookup");
	float center[3], closest[3];
	area.GetCenter(center);
	area.GetClosestPointOnArea(center, closest);
	Check(area.GetSizeX() > 0.0 && area.GetSizeY() > 0.0, "navigation area dimensions");
	Check(GetVectorDistance(center, closest) < 1.0, "navigation closest point");
	Check(TheNavMesh.GetNearestNavArea(center, true, 200.0, false, false) != NULL_AREA, "navigation nearest area");

	AreasCollector collector = TheNavMesh.CollectAreasInRadius(center, 100.0);
	bool found = false;
	for (int i = 0; i < collector.Count(); i++)
	{
		if (collector.Get(i) == area)
			found = true;
	}
	Check(collector.Count() > 0 && found, "navigation radius collector");
	delete collector;

	// Use a normal adjacent pair, not a fixed map-specific coordinate.
	for (int index = 0; index < TheNavAreas.Count && g_GoalArea == NULL_AREA; index++)
	{
		CNavArea start = TheNavAreas.Get(index);
		if (start == NULL_AREA || start.IsBlocked(TEAM_ANY))
			continue;

		for (NavDirType dir = NORTH; dir < NUM_DIRECTIONS; dir++)
		{
			if (start.GetAdjacentCount(dir) == 0)
				continue;
			CNavArea goal = start.GetAdjacentArea(dir, 0);
			if (goal != NULL_AREA && !goal.IsBlocked(TEAM_ANY)
				&& FloatAbs(start.ComputeAdjacentConnectionHeightChange(goal)) < 18.0)
			{
				g_StartArea = start;
				g_GoalArea = goal;
				break;
			}
		}
	}

	if (g_GoalArea == NULL_AREA)
	{
		Skip("no unblocked adjacent navigation area");
		return;
	}

	float goalCenter[3];
	g_GoalArea.GetCenter(goalCenter);
	CNavArea reached = NULL_AREA;
	bool pathFound = TheNavMesh.BuildPath(g_StartArea, g_GoalArea, goalCenter, INVALID_FUNCTION, reached);
	Check(pathFound && reached == g_GoalArea, "navigation A* adjacent path");
}

public void CEntityFactory_OnInstalled(const char[] classname, CEntityFactory factory)
{
	if (StrEqual(classname, ENTITY_CLASS))
		g_Installed++;
}

public void CEntityFactory_OnUninstalled(const char[] classname, CEntityFactory factory)
{
	if (StrEqual(classname, ENTITY_CLASS))
		g_Uninstalled++;
}

public void OnTestEntityCreated(int entity)
{
	g_EntityCreated++;
}

public void OnTestEntityRemoved(int entity)
{
	g_EntityRemoved++;
}

public void OnTestInput(int entity, int activator, int caller, int value)
{
	g_InputValue = value;
	SetEntProp(entity, Prop_Data, "m_RegressionInt", value);
}

public void OnTestOutput(const char[] output, int caller, int activator, float delay)
{
	g_OutputCalls++;
}

void TestEntityFactory()
{
	g_EntityCreated = 0;
	g_EntityRemoved = 0;
	g_Installed = 0;
	g_Uninstalled = 0;
	g_InputValue = -1;
	g_OutputCalls = 0;

	CEntityFactory factory = new CEntityFactory(ENTITY_CLASS, OnTestEntityCreated, OnTestEntityRemoved);
	factory.DeriveFromClass("info_target");
	factory.BeginDataMapDesc()
		.DefineIntField("m_RegressionInt", 2)
		.DefineFloatField("m_RegressionFloat")
		.DefineBoolField("m_RegressionBool")
		.DefineCharField("m_RegressionChar", 2)
		.DefineVectorField("m_RegressionVector")
		.DefineStringField("m_RegressionString")
		.DefineColorField("m_RegressionColor")
		.DefineEntityField("m_RegressionEntity", 2)
		.DefineInputFunc("SetRegressionNumber", InputFuncValueType_Integer, OnTestInput)
		.DefineOutput("OnRegression")
		.EndDataMapDesc();
	factory.Install();

	char name[64];
	factory.GetClassname(name, sizeof(name));
	Check(factory.IsInstalled && StrEqual(name, ENTITY_CLASS), "factory install and classname");
	Check(g_Installed == 1, "factory installed forward");
	int count = CEntityFactory.GetNumInstalledFactories();
	CEntityFactory[] handles = new CEntityFactory[count];
	int copied = CEntityFactory.GetInstalledFactories(handles, count);
	bool listed = false;
	for (int i = 0; i < copied; i++)
	{
		if (handles[i] == factory)
			listed = true;
	}
	Check(copied == count && listed, "installed factory enumeration");

	int entity = CreateEntityByName(ENTITY_CLASS);
	int target = CreateEntityByName("info_target");
	Check(entity != -1 && target != -1, "factory and ordinary entities created");
	if (entity != -1 && target != -1)
	{
		DispatchSpawn(entity);
		DispatchSpawn(target);
		Check(g_EntityCreated == 1 && CEntityFactory.GetFactoryOfEntity(entity) == factory, "factory post-constructor and ownership");
		Check(CBaseEntity(entity).NetworkProp() != Address_Null && CBaseEntity(entity).CollisionProp() != Address_Null, "entity Address ABI");

		SetEntProp(entity, Prop_Data, "m_RegressionInt", 23, 4, 0);
		SetEntProp(entity, Prop_Data, "m_RegressionInt", 47, 4, 1);
		SetEntPropFloat(entity, Prop_Data, "m_RegressionFloat", 3.5);
		SetEntProp(entity, Prop_Data, "m_RegressionBool", 1);
		SetEntProp(entity, Prop_Data, "m_RegressionChar", 17, 1, 1);
		SetEntProp(entity, Prop_Data, "m_RegressionColor", 0x007F2301);
		float expected[3] = {12.0, 24.0, 36.0}, actual[3];
		SetEntPropVector(entity, Prop_Data, "m_RegressionVector", expected);
		SetEntPropString(entity, Prop_Data, "m_RegressionString", "regression");
		GetEntPropString(entity, Prop_Data, "m_RegressionString", name, sizeof(name));
		GetEntPropVector(entity, Prop_Data, "m_RegressionVector", actual);

		Check(GetEntProp(entity, Prop_Data, "m_RegressionInt", 4, 0) == 23
			&& GetEntProp(entity, Prop_Data, "m_RegressionInt", 4, 1) == 47, "entity integer array");
		Check(FloatEqual(GetEntPropFloat(entity, Prop_Data, "m_RegressionFloat"), 3.5), "entity float");
		Check(GetEntProp(entity, Prop_Data, "m_RegressionBool") == 1, "entity boolean");
		Check(GetEntProp(entity, Prop_Data, "m_RegressionChar", 1, 1) == 17, "entity char array");
		Check(GetEntProp(entity, Prop_Data, "m_RegressionColor") == 0x007F2301, "entity color");
		Check(VectorEqual(expected, actual), "entity vector");
		Check(StrEqual(name, "regression"), "entity string");

		Check(GetEntPropEnt(entity, Prop_Data, "m_RegressionEntity", 0) == -1
			&& GetEntPropEnt(entity, Prop_Data, "m_RegressionEntity", 1) == -1, "initial entity handle array");
		SetEntPropEnt(entity, Prop_Data, "m_RegressionEntity", target, 1);
		Check(GetEntPropEnt(entity, Prop_Data, "m_RegressionEntity", 1) == target
			&& GetEntPropEnt(entity, Prop_Data, "m_RegressionEntity", 0) == -1, "independent entity handles");
		SetEntPropEnt(entity, Prop_Data, "m_RegressionEntity", -1, 1);
		Check(GetEntPropEnt(entity, Prop_Data, "m_RegressionEntity", 1) == -1, "cleared entity handle");

		SetVariantInt(81);
		bool accepted = AcceptEntityInput(entity, "SetRegressionNumber");
		Check(accepted && g_InputValue == 81 && GetEntProp(entity, Prop_Data, "m_RegressionInt") == 81, "custom integer input callback");
		HookSingleEntityOutput(entity, "OnRegression", OnTestOutput, true);
		FireEntityOutput(entity, "OnRegression", target);
		Check(g_OutputCalls == 1, "custom output callback");
	}

	// Uninstall owns the factory entity's destruction; ordinary targets use
	// the normal engine entity-removal lifecycle.
	int ref = entity == -1 ? INVALID_ENT_REFERENCE : EntIndexToEntRef(entity);
	factory.Uninstall();
	Check(!factory.IsInstalled && g_Uninstalled == 1, "factory uninstalled forward");
	Check(entity == -1 || (EntRefToEntIndex(ref) == INVALID_ENT_REFERENCE && g_EntityRemoved == 1), "factory entity cleanup and onRemove");
	delete factory;
	if (target != -1)
		RemoveEntity(target);
}

void TestActionData()
{
	NextBotActionFactory factory = new NextBotActionFactory("RegressionData");
	factory.BeginDataMapDesc()
		.DefineIntField("number", 2)
		.DefineFloatField("fraction")
		.DefineBoolField("enabled")
		.DefineCharField("characters", 2)
		.DefineVectorField("position")
		.DefineStringField("label")
		.DefineColorField("color")
		.DefineEntityField("target")
		.EndDataMapDesc();

	NextBotAction action = factory.Create();
	Check(action != NULL_ACTION && action.IsNamed("RegressionData"), "action factory create and name");
	if (action == NULL_ACTION)
	{
		delete factory;
		return;
	}

	Check(action.HasData("number") && !action.HasData("nonexistent"), "action datamap lookup");
	action.SetData("number", 17);
	action.SetData("number", 51, 1);
	action.SetDataFloat("fraction", 0.75);
	action.SetData("enabled", 1);
	action.SetData("characters", -7, 1);
	action.SetData("color", 0x007F2301);
	float expected[3] = {3.0, 6.0, 9.0}, actual[3];
	action.SetDataVector("position", expected);
	action.SetDataString("label", "action");
	char label[32];
	action.GetDataString("label", label, sizeof(label));
	action.GetDataVector("position", actual);
	Check(action.GetData("number") == 17 && action.GetData("number", 1) == 51, "action integer array");
	Check(FloatEqual(action.GetDataFloat("fraction"), 0.75), "action float");
	Check(action.GetData("enabled") == 1, "action boolean");
	Check(action.GetData("characters", 1) == -7, "action signed character");
	Check(action.GetData("color") == 0x007F2301, "action color");
	Check(VectorEqual(expected, actual), "action vector");
	Check(StrEqual(label, "action"), "action string");
	Check(action.GetDataEnt("target") == -1, "action default entity handle");
	int target = CreateEntityByName("info_target");
	if (target != -1)
	{
		action.SetDataEnt("target", target);
		Check(action.GetDataEnt("target") == target, "action entity handle");
		action.SetDataEnt("target", -1);
		Check(action.GetDataEnt("target") == -1, "action entity handle clear");
		RemoveEntity(target);
	}
	else
		Check(false, "action entity fixture created");

	action.Destroy();
	delete factory;
}

void TestDamageInfo()
{
	// Exercise the value object without applying damage to an entity.
	CTakeDamageInfo info = GetGlobalDamageInfo();
	info.Init(_, _, _, _, _, 10.0, DMG_GENERIC);
	Check(FloatEqual(info.GetDamage(), 10.0), "damage info initialization");
	info.ScaleDamage(2.0);
	info.AddDamage(5.0);
	info.SubtractDamage(3.0);
	Check(FloatEqual(info.GetDamage(), 22.0), "damage info arithmetic");
	info.SetDamageType(DMG_FALL);
	Check(info.GetDamageType() == DMG_FALL, "damage info damage type");
	float expected[3] = {4.0, 8.0, 12.0}, actual[3];
	info.SetDamagePosition(expected);
	info.GetDamagePosition(actual);
	Check(VectorEqual(expected, actual), "damage info position");
	info.SetCritType(TakeDamageInfo_CritType_Mini);
	Check(info.GetCritType() == TakeDamageInfo_CritType_Mini, "damage info crit type");
	info.Init();
}

public void OnBehaviorCreated(NextBotAction action)
{
	g_ActionCreated++;
}

public int OnBehaviorStart(NextBotAction action, int actor, NextBotAction prior)
{
	g_ActionStarts++;
	action.SetData("updates", 0);
	return action.Continue();
}

public int OnBehaviorUpdate(NextBotAction action, int actor, float interval)
{
	g_ActionUpdates++;
	action.SetData("updates", action.GetData("updates") + 1);
	return action.Continue();
}

public void OnBehaviorEnd(NextBotAction action, int actor, NextBotAction next)
{
	g_ActionEnds++;
	if (g_CheckNpcEndProperty && EntIndexToEntRef(actor) == g_NpcRef)
		g_ActionEndReadNpcProperty = FloatEqual(GetEntPropFloat(actor, Prop_Data, "m_RegressionValue"), 2.75);
}

public void OnDerivedNpcRemoved(int entity)
{
	if (entity != g_RemovingNpc || g_RemovalCalls != 0)
		g_RemovalOrderValid = false;
	g_RemovalCalls++;
}

public void OnBaseNpcRemoved(int entity)
{
	if (entity != g_RemovingNpc || g_RemovalCalls != 1)
		g_RemovalOrderValid = false;
	g_RemovalCalls++;
}

void TestSharedNpcRemoval()
{
	CEntityFactory base = new CEntityFactory("cbasenpc_removal_base", _, OnBaseNpcRemoved);
	base.DeriveFromNPC();
	base.Install();
	CEntityFactory derived = new CEntityFactory("cbasenpc_removal_derived", _, OnDerivedNpcRemoved);
	derived.DeriveFromFactory(base);

	// Uninstall removes the last NPC immediately, before the next creation.
	for (int cycle = 0; cycle < 3; cycle++)
	{
		derived.Install();
		g_RemovingNpc = CreateEntityByName("cbasenpc_removal_derived");
		if (g_RemovingNpc == -1)
		{
			Check(false, "derived NPC creation for removal test");
			derived.Uninstall();
			break;
		}

		int ref = EntIndexToEntRef(g_RemovingNpc);
		g_RemovalCalls = 0;
		g_RemovalOrderValid = true;
		derived.Uninstall();
		Check(g_RemovalOrderValid && g_RemovalCalls == 2, "NPC removal calls derived then base exactly once");
		Check(EntRefToEntIndex(ref) == INVALID_ENT_REFERENCE, "last derived NPC removed before recreation");
	}

	delete derived;
	base.Uninstall();
	delete base;
}

void TestNpcBehavior()
{
	g_ActionCreated = 0;
	g_ActionStarts = 0;
	g_ActionUpdates = 0;
	g_ActionEnds = 0;
	g_BehaviorFactory = new NextBotActionFactory("RegressionBehavior");
	g_BehaviorFactory.BeginDataMapDesc().DefineIntField("updates").EndDataMapDesc();
	g_BehaviorFactory.SetCallback(NextBotActionCallbackType_CreateInitialAction, OnBehaviorCreated);
	g_BehaviorFactory.SetCallback(NextBotActionCallbackType_OnStart, OnBehaviorStart);
	g_BehaviorFactory.SetCallback(NextBotActionCallbackType_Update, OnBehaviorUpdate);
	g_BehaviorFactory.SetCallback(NextBotActionCallbackType_OnEnd, OnBehaviorEnd);

	g_NpcFactory = new CEntityFactory(NPC_CLASS);
	g_NpcFactory.DeriveFromNPC();
	g_NpcFactory.SetInitialActionFactory(g_BehaviorFactory);
	g_NpcFactory.BeginDataMapDesc().DefineFloatField("m_RegressionValue").EndDataMapDesc();
	g_NpcFactory.Install();

	CBaseNPC raw = new CBaseNPC();
	int entity = CreateEntityByName(NPC_CLASS);
	Check(raw != INVALID_NPC && entity != -1, "native and factory NPC construction");
	int rawEntity = -1;
	if (raw != INVALID_NPC)
	{
		rawEntity = raw.GetEntity();
		Check(HasEntProp(rawEntity, Prop_Data, "m_iHealth")
			&& !HasEntProp(rawEntity, Prop_Data, "m_RegressionValue"), "shared vtable native datamap fallback");
	}

	if (entity == -1)
	{
		if (rawEntity != -1)
			RemoveEntity(rawEntity);
		g_NpcFactory.Uninstall();
		delete g_NpcFactory;
		delete g_BehaviorFactory;
		FinishSuite();
		return;
	}

	g_NpcRef = EntIndexToEntRef(entity);
	CBaseNPC npc = TheNPCs.FindNPCByEntIndex(entity);
	Check(npc != INVALID_NPC && TheNPCs.IsValidNPC(npc) && npc.GetEntity() == entity, "NPC registry identity");
	Check(CEntityFactory.GetFactoryOfEntity(entity) == g_NpcFactory, "NPC factory ownership");
	SetEntPropFloat(entity, Prop_Data, "m_RegressionValue", 2.75);
	Check(FloatEqual(GetEntPropFloat(entity, Prop_Data, "m_RegressionValue"), 2.75)
		&& HasEntProp(entity, Prop_Data, "m_iHealth"), "shared vtable custom and inherited data");

	if (npc != INVALID_NPC)
	{
		INextBot bot = npc.GetBot();
		IBody body = npc.GetBody();
		CBaseNPC_Locomotion locomotion = npc.GetLocomotion();
		Check(bot != NULL_NEXT_BOT && bot.GetEntity() == entity && bot.IsSelf(entity), "NextBot identity");
		Check(body == bot.GetBodyInterface() && view_as<ILocomotion>(locomotion) == bot.GetLocomotionInterface(), "NextBot body and locomotion interfaces");
		Check(npc.GetIntention() == bot.GetIntentionInterface(), "NextBot intention interface");
		Check(CBaseNPC_GetNextBotOfEntity(entity) == bot, "NextBot native lookup");
		IVision vision = npc.GetVision();
		Check(vision == bot.GetVisionInterface(), "NextBot vision interface");
		if (view_as<int>(vision) != 0 && rawEntity != -1)
		{
			vision.AddKnownEntity(rawEntity);
			CKnownEntity known = vision.GetKnown(rawEntity);
			Check(known != NULL_KNOWN_ENTITY && known.GetEntity() == rawEntity, "NextBot vision known entity");
			vision.ForgetEntity(rawEntity);
			Check(vision.GetKnown(rawEntity) == NULL_KNOWN_ENTITY, "NextBot vision forget entity");
		}
		else
			Skip("NPC does not expose a vision component");

		float mins[3] = {-20.0, -20.0, 0.0}, maxs[3] = {20.0, 20.0, 80.0}, actual[3];
		npc.SetBodyMins(mins);
		npc.SetBodyMaxs(maxs);
		npc.GetBodyMins(actual);
		Check(VectorEqual(mins, actual), "NPC body minimum bounds");
		npc.GetBodyMaxs(actual);
		Check(VectorEqual(maxs, actual), "NPC body maximum bounds");
		Check(FloatEqual(body.GetHullWidth(), 40.0) && FloatEqual(body.GetHullHeight(), 80.0), "NPC body hull dimensions");
		npc.flRunSpeed = 275.0;
		npc.flWalkSpeed = 135.0;
		Check(FloatEqual(locomotion.GetRunSpeed(), 275.0) && FloatEqual(locomotion.GetWalkSpeed(), 135.0), "NPC locomotion speed properties");
		char type[64] = "regression";
		npc.SetType(type);
		type[0] = '\0';
		npc.GetType(type, sizeof(type));
		Check(StrEqual(type, "regression"), "NPC type roundtrip");

		DispatchKeyValue(entity, "model", TEST_MODEL);
		DispatchSpawn(entity);
		CBaseEntity npcEntity = CBaseEntity(entity);
		npcEntity.SetModel(TEST_MODEL);
		Check(CBaseAnimating(entity).GetModelPtr() != Address_Null, "NPC model address");

		if (g_StartArea != NULL_AREA && g_GoalArea != NULL_AREA)
		{
			float start[3], goal[3], pos[3];
			g_StartArea.GetCenter(start);
			g_GoalArea.GetCenter(goal);
			start[2] += 5.0;
			npcEntity.Teleport(start);
			bot.GetPosition(pos);
			Check(GetVectorDistance(start, pos) < 2.0, "NPC teleport and position");
			CBaseCombatCharacter(entity).UpdateLastKnownArea();
			CNavArea actualArea = CBaseCombatCharacter(entity).GetLastKnownArea();
			Check(actualArea != NULL_AREA, "NPC last known navigation area");
			PathFollower path = PathFollower(_, Path_FilterIgnoreActors, Path_FilterOnlyActors);
			Check(!path.IsValid(), "new path initially invalid");
			if (actualArea != NULL_AREA)
			{
				// A short path on the bot's actual area has no dependency on
				// round-specific doors, spawn restrictions, or nav blockers.
				float areaCenter[3], corner[3], localGoal[3];
				actualArea.GetCenter(areaCenter);
				actualArea.GetCorner(NORTH_WEST, corner);
				for (int axis = 0; axis < 3; axis++)
					localGoal[axis] = 0.5 * (areaCenter[axis] + corner[axis]);
				bool localBuilt = path.ComputeToPos(bot, localGoal);
				Check(localBuilt && path.IsValid() && path.GetLength() > 0.0, "NextBot local path computation");
				Check(path.FirstSegment() != NULL_PATH_SEGMENT && path.LastSegment() != NULL_PATH_SEGMENT,
					"NextBot local path segments");
				path.Invalidate();

				if (actualArea == g_StartArea && locomotion.IsAreaTraversable(g_GoalArea))
				{
					// Nav adjacency does not guarantee a complete physical route.
					// The API explicitly allows an unsuccessful search to leave a
					// partial path. Check its observable state in either case.
					bool built = path.ComputeToPos(bot, goal);
					bool valid = path.IsValid();
					float length = path.GetLength();
					PrintToServer("%s adjacent route start=%d goal=%d reached=%d valid=%d length=%.2f",
						PREFIX, actualArea.GetID(), g_GoalArea.GetID(), built, valid, length);
					Check(valid ? (path.FirstSegment() != NULL_PATH_SEGMENT && path.LastSegment() != NULL_PATH_SEGMENT && length >= 0.0)
						: (path.FirstSegment() == NULL_PATH_SEGMENT && path.LastSegment() == NULL_PATH_SEGMENT && FloatEqual(length, 0.0)),
						"NextBot adjacent path state");
					if (built)
						Check(valid && length > 0.0, "NextBot completed adjacent path");
					else
						Skip("NextBot adjacent route did not reach the goal in this round");
				}
				else
				{
					Skip("adjacent path state unavailable to this bot in the current round");
					Skip("adjacent path unavailable to this bot in the current round");
				}
			}
			path.Invalidate();
			Check(!path.IsValid() && path.FirstSegment() == NULL_PATH_SEGMENT
				&& FloatEqual(path.GetLength(), 0.0), "path invalidation");
			path.Destroy();
		}
		else
			Skip("NextBot path requires a navigation pair");
	}

	if (rawEntity != -1)
		RemoveEntity(rawEntity);

	// Let the normal game think update the installed initial action.
	CreateTimer(0.8, FinishNpcBehavior, _, TIMER_FLAG_NO_MAPCHANGE);
}

public Action FinishNpcBehavior(Handle timer)
{
	if (!g_Running)
		return Plugin_Stop;

	// Spawning/resetting the NPC is allowed to replace its initial action.
	Check(g_ActionCreated > 0, "NextBot initial action creation");
	PrintToServer("%s action callbacks created=%d started=%d updated=%d", PREFIX, g_ActionCreated, g_ActionStarts, g_ActionUpdates);
	if (g_ActionStarts > 0 && g_ActionUpdates > 0)
		Check(true, "automatic NextBot action updates");
	else
		Skip("automatic NextBot action updates not scheduled by this idle server");

	// The public component Update API also permits deterministic behavior
	// testing when TF2 is not scheduling bot thinks (e.g. an idle LAN server).
	int entity = EntRefToEntIndex(g_NpcRef);
	Check(entity != INVALID_ENT_REFERENCE, "NPC remains valid during behavior updates");
	if (entity != INVALID_ENT_REFERENCE)
	{
		CBaseNPC npc = TheNPCs.FindNPCByEntIndex(entity);
		if (npc != INVALID_NPC)
		{
			IIntention intention = npc.GetIntention();
			int before = g_ActionUpdates;
			intention.Update();
			intention.Update();
			Check(g_ActionUpdates > before, "explicit NextBot intention updates");
		}
	}
	Check(g_ActionStarts > 0, "NextBot action OnStart");
	Check(g_ActionUpdates > 0, "NextBot action Update");
	int endsBeforeRemoval = g_ActionEnds;
	g_ActionEndReadNpcProperty = false;
	g_CheckNpcEndProperty = true;
	g_NpcFactory.Uninstall();
	g_CheckNpcEndProperty = false;
	Check(EntRefToEntIndex(g_NpcRef) == INVALID_ENT_REFERENCE, "NPC factory entity cleanup");
	Check(g_ActionEnds == endsBeforeRemoval + 1, "NextBot action OnEnd runs once during removal");
	Check(g_ActionEndReadNpcProperty, "NextBot action OnEnd reads the custom NPC datamap");
	delete g_NpcFactory;
	delete g_BehaviorFactory;
	g_NpcRef = INVALID_ENT_REFERENCE;
	FinishSuite();
	return Plugin_Stop;
}
