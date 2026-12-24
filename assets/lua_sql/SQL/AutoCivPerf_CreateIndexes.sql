-- AutoCivPerf_Load: indexes on foreign-key child columns, created before any other mod component.
--
-- Why: the game applies all mod SQL/XML in one transaction with PRAGMA foreign_keys=ON and
-- defer_foreign_keys=ON. While deferred FK violations are outstanding, every insert/delete on a
-- parent table (RequirementSets, Requirements, Modifiers, Types) makes SQLite look up the child
-- tables; without an index on the child column that is a full table scan per row.
-- Offline replay of a full HID content update (devtools/content_replay.py): 52.8 s -> 12.5 s,
-- final database row-for-row identical (all 579 tables, rowid order included).
--
-- Only non-unique indexes on tables that exist in the base game database. They change no data.
-- AutoCivPerf_DropIndexes.sql removes them again at the end of the content update, so the
-- database the game runs with has exactly the same schema as without this mod.
-- The set was chosen by measurement: these 8 give the saving; CivicModifiers.ModifierId was
-- rejected because it changes the row order (GameInfo Index) of 3 tables.

CREATE INDEX IF NOT EXISTS AUTOCIVPERF_IX_Modifiers_OwnerRequirementSetId ON Modifiers(OwnerRequirementSetId);
CREATE INDEX IF NOT EXISTS AUTOCIVPERF_IX_Modifiers_SubjectRequirementSetId ON Modifiers(SubjectRequirementSetId);
CREATE INDEX IF NOT EXISTS AUTOCIVPERF_IX_RequirementSetRequirements_RequirementId ON RequirementSetRequirements(RequirementId);
CREATE INDEX IF NOT EXISTS AUTOCIVPERF_IX_TraitModifiers_ModifierId ON TraitModifiers(ModifierId);
CREATE INDEX IF NOT EXISTS AUTOCIVPERF_IX_DynamicModifiers_CollectionType ON DynamicModifiers(CollectionType);
CREATE INDEX IF NOT EXISTS AUTOCIVPERF_IX_DynamicModifiers_EffectType ON DynamicModifiers(EffectType);
CREATE INDEX IF NOT EXISTS AUTOCIVPERF_IX_UnitAbilityModifiers_ModifierId ON UnitAbilityModifiers(ModifierId);
CREATE INDEX IF NOT EXISTS AUTOCIVPERF_IX_DistrictModifiers_ModifierId ON DistrictModifiers(ModifierId);
