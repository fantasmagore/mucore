-- MU skill definitions (data-driven replacement for the old hardcoded s_muSkills table).
-- Run against acore_world, then use .mureload in game. Safe to run more than once:
-- existing rows are kept (INSERT IGNORE), so your edits are never overwritten.
--
-- base_dmg / eng_per_bonus : skill's own damage = base_dmg + ENERGY / eng_per_bonus
-- element   : darkness | earth | wind | fire | water (descriptive only for now)
-- mu_range  : MU range units (yards = mu_range * 5)
-- archetype : informational for now (single_target, ground_zone, moving_zone,
--             self_aoe, beam, movement, helper)

CREATE TABLE IF NOT EXISTS `mu_skill` (
  `spell_id` INT UNSIGNED NOT NULL,
  `name` VARCHAR(64) NOT NULL DEFAULT '',
  `archetype` VARCHAR(32) NOT NULL DEFAULT 'single_target',
  `element` VARCHAR(16) NOT NULL DEFAULT 'wind',
  `is_attack` TINYINT UNSIGNED NOT NULL DEFAULT 1,
  `base_dmg` INT UNSIGNED NOT NULL DEFAULT 0,
  `eng_per_bonus` INT UNSIGNED NOT NULL DEFAULT 0,
  `mu_range` TINYINT UNSIGNED NOT NULL DEFAULT 0,
  PRIMARY KEY (`spell_id`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COMMENT='MUCore skill definitions';

INSERT IGNORE INTO `mu_skill`
  (`spell_id`,`name`,`archetype`,`element`,`is_attack`,`base_dmg`,`eng_per_bonus`,`mu_range`) VALUES
(300000,'Energy Ball','single_target','wind',1,3,30,6),
(300001,'Meteorite','single_target','earth',1,21,45,6),
(300002,'Lightning','single_target','wind',1,17,40,3), -- range 3 = 15yd (halved)
(300003,'Fire Ball','single_target','fire',1,8,30,6),
(300004,'Poison','ground_zone','darkness',1,12,50,6),
(300005,'Flame','ground_zone','fire',1,25,100,3), -- dummy cast: spawns FlameSpiritNPC (190011), which casts the pool 300305
(300305,'Flame','helper','fire',1,25,100,0), -- Flame Pool: ground pool cast by the Flame Spirit. NOT learned by players
(300006,'Ice','single_target','water',1,10,45,6),
(300007,'Twister','moving_zone','wind',1,15,60,3), -- dummy cast: spawns TwisterNPC (190010), which casts pool 300307 every 500ms
(300307,'Twister','helper','wind',1,15,60,0), -- Twister Pool: wind pool cast by the Twister creature. NOT learned by players
(300008,'Power Wave','single_target','wind',1,14,30,6),
(300009,'Teleport','movement','wind',0,0,0,0), -- Blink clone, no damage
(300010,'Evil Spirit','self_aoe','darkness',1,20,40,6), -- dummy cast: EvilSpiritStrike does the damage around the caster; SpawnEvilSpirits is cosmetic only
(300011,'Evil Spirit','helper','darkness',1,20,40,0), -- damage spell cast per orb hit. NEVER learned directly
(300104,'Poisoned','helper','darkness',1,6,60,0), -- Poison pool lingering DoT, 25% per tick chance
(300106,'Frozen','helper','water',1,0,0,0), -- Ice freeze debuff (root, 3s), 10% chance per hit
(300308,'Hell Fire','self_aoe','fire',0,0,0,0), -- dummy cast: jump, then HellFireExplode casts 300309 on targets
(300309,'Hell Fire','helper','fire',1,120,200,0), -- Hell Fire damage spell, cast per target
(300310,'Aqua Beam','beam','water',0,0,0,0), -- dummy cast: SpawnAquaBeam (npc 190014)
(300311,'Aqua Beam','helper','water',1,80,200,0); -- Aqua Beam damage spell, cast per target per tick
