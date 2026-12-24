-- AutoCivPerf_Load: runs last (LoadOrder 100000000). Removes the indexes created by
-- AutoCivPerf_CreateIndexes.sql so that the gameplay database the game uses afterwards has the same
-- schema as without this mod (no change to query plans of the engine or of Lua at run time).
DROP INDEX IF EXISTS AUTOCIVPERF_IX_Modifiers_OwnerRequirementSetId;
DROP INDEX IF EXISTS AUTOCIVPERF_IX_Modifiers_SubjectRequirementSetId;
DROP INDEX IF EXISTS AUTOCIVPERF_IX_RequirementSetRequirements_RequirementId;
DROP INDEX IF EXISTS AUTOCIVPERF_IX_TraitModifiers_ModifierId;
DROP INDEX IF EXISTS AUTOCIVPERF_IX_DynamicModifiers_CollectionType;
DROP INDEX IF EXISTS AUTOCIVPERF_IX_DynamicModifiers_EffectType;
DROP INDEX IF EXISTS AUTOCIVPERF_IX_UnitAbilityModifiers_ModifierId;
DROP INDEX IF EXISTS AUTOCIVPERF_IX_DistrictModifiers_ModifierId;
