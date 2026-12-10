#pragma once

// Gunshots cut off (docs/sound.md). Each shot, from any soldier, first sends AEMS event 9 (CWeapon::FireBullet,
// 0x991C7), on which the sound bank's gunfire modules end gunshots still sounding to make room: in a big fight the
// other soldiers' shots cut the player's off, and a machine gun its own. With gunfire_tails (settings.toml, default
// true) the player's last shots are not ended while they sound; false is the console's behaviour.
namespace gunfire {

extern bool g_tails;

// a quick load: forgets the kept gunshots (AEMS instance ids go back to the save's)
void Reset();

}  // namespace gunfire
