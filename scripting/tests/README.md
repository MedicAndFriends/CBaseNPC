# Local CBaseNPC functional tests

These are manual-only SourcePawn plugins for a dedicated, isolated TF2 test
server. They are not compiled or executed by CI and should not be loaded on a
public server.

Compile `cbasenpc_regression.sp` with the SourcePawn compiler and include files
that match the installed SourceMod version, plus the repository's
`scripting/include` directory. Put the compiled plugin in the test server's
SourceMod plugins directory. Use a stock map with an available navigation mesh.

## Commands

- `cbasenpc_regression_run`: run the functional suite. It creates its own
  ordinary entity and NPC fixtures, verifies their APIs, then removes them.
  Wait for the `RESULT` line before starting another test or changing maps.
- `cbasenpc_regression_status`: report completed runs, accumulated failures,
  and observed map and round events.
- The smaller `cbasenpc_smoke.sp` plugin remains available separately.

Each assertion logs PASS, FAIL, or SKIP. A native error, missing RESULT line,
or nonzero failure count is a failed/incomplete run. If the suite is interrupted,
reload the test plugin before trying again.

## Coverage

- Factory ownership, installation enumeration and forwards, removal callbacks,
  ordinary entity creation and cleanup.
- Three cycles of creating and removing the last derived NPC. Each cycle
  checks that the derived and base removal callbacks run once in that order
  for the expected entity and that its reference expires before recreation.
- Int, float, bool, char, vector, string, color, and entity-handle datamaps;
  array isolation, custom inputs, and custom outputs.
- Standalone NextBot action factory data and action lifecycle; attached initial
  behavior, OnStart/Update/OnEnd, and explicit intention updates. During factory
  removal, OnEnd must run once and read the NPC's custom datamap field.
- Native and custom shared-vtable datamaps, NPC registry, NextBot component
  interfaces, vision memory, model Address, body bounds, locomotion properties,
  and position.
- Native navigation mesh and area enumeration, lookup, geometry, collector,
  A* and NextBot path computation/invalidation.
- CTakeDamageInfo value operations (no actual gameplay damage is applied).

## Lifecycle validation

Run the suite at ordinary lifecycle milestones on the test server: initial map
load, after a real game round has restarted, and once a different stock map has
fully started. Confirm the observed MAP_START, MAP_END, ROUND_START, and RESULT
lines, with completed runs and zero failures. Do not change maps while a suite
run is still active.

Idle servers may not automatically schedule NextBot thinks. The suite records
that scheduling check as SKIP in this case; it still verifies behavior via the
public intention Update API. Use a normal active round to cover automatic
scheduling as well. Maps without a loaded navmesh skip navigation-dependent
checks rather than falsely failing unrelated APIs. The local NextBot path and
adjacent-area A* route must succeed when the fixture is available. A full
NextBot route between adjacent areas can depend on current physical geometry
or round restrictions: a documented partial/no-path result is logged and its
path state is validated, with the full-route check marked SKIP.

## NextBot behavior contract suite

Compile and install `cbasenpc_nextbot_contract.sp` in the same manner, and
run `cbasenpc_nextbot_contract_run` on an active round. It logs up to 64
individual assertions plus an exact callback trace and a final RESULT line. Allow up to
seven seconds for natural goal completion. Run separately from the general
regression suite and repeat after normal round and map transitions.

The expectations are derived from Valve's Source SDK 2013 server NextBot code:

- `NextBot/NextBotBehavior.h`: contained actions start and update before
  their parent; event transitions are applied on update; SuspendFor/Done
  preserve the action stack and resume the previous action; ChangeTo
  replaces it while retaining its parent. Contextual queries search the
  innermost active action, buried actions, and containing actions in
  that order until an answer is defined.
- `NextBot/NextBotGroundLocomotion.cpp`: Run, Walk and Stop set the desired
  speed to the configured run speed, walk speed and zero respectively.
  The base setter for speed limit is a no-op; ground locomotion computes
  its actual limit from posture. The movement update must also honor an
  intention query veto.
- `NextBot/Path/NextBotPath.cpp`, `NextBotPath.h` and
  `NextBotPathFollow.cpp`: same-area path endpoints, segment links, length,
  initial follower goal, cursor clamping, current-path registration and
  natural goal arrival. The movement fixture uses an unobstructed, flat
  local navigation area and checks that the NPC physically approaches the
  goal when permission is restored and receives an OnMoveToSuccess event.
- `NextBot/Path/NextBotChasePath.h` and `NextBotChasePath.cpp`: a
  stationary goal marker has no velocity lead; small movements do not
  trigger a repath, larger movements do, repathing is throttled, and
  invalidation permits a new route to the moved marker.

These are behavioral assertions, not just native-call availability checks.
The path fixture is skipped when no suitable navigation area is available;
automatic movement is skipped if no action updates are scheduled on an idle
server. The actual movement checks must be exercised in an active round.

For an isolated server without human players, `tf_bot_join_after_player 0`
and a small normal bot quota can keep TF2's simulation active. Wait until
a real `teamplay_round_start` has occurred before running the motion checks.
