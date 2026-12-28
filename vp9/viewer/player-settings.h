#ifndef MOONSHOT_PLAYER_SETTINGS_H
#define MOONSHOT_PLAYER_SETTINGS_H

#include <stdbool.h>
#include <windows.h>
#include "moon-trace.h"
#pragma comment(lib, "advapi32.lib")

static const wchar_t player_settings_key[] = L"Software\\Moonshot\\Player";
static const wchar_t player_mute_key[] = L"Mute";
static const wchar_t player_loop_key[] = L"Loop";
static const wchar_t player_volume_key[] = L"Volume";

static DWORD player_setting_read(HKEY key, const wchar_t* name, DWORD fallback, DWORD maximum) {
  DWORD value, size = sizeof value, type;
  if (RegQueryValueExW(key, name, NULL, &type, (BYTE*)&value, &size) != ERROR_SUCCESS ||
      type != REG_DWORD || size != sizeof value || value > maximum) return fallback;
  return value;
}

// Load once before any window or audio worker can observe the defaults.
// Merely opening the player never creates a key. Return whether to save changes.
static bool player_settings_load(bool disabled, bool* muted, bool* looping, unsigned* volume) {
  MS_TRACE(SETTINGS_LOAD, disabled, 0, 0, 0);
  *muted = false;
  *looping = true;
  *volume = 100;
  wchar_t opt_out[2];
  if (disabled || (GetEnvironmentVariableW(L"MOONSHOT_NO_SETTINGS", opt_out, 2) == 1 &&
                   opt_out[0] == L'1')) {
    MS_TRACE(SETTINGS_READY, 0, 0, 0, 0);
    return false;
  }
  HKEY key;
  LSTATUS status = RegOpenKeyExW(HKEY_CURRENT_USER, player_settings_key, 0, KEY_QUERY_VALUE, &key);
  if (status == ERROR_SUCCESS) {
    *muted = player_setting_read(key, player_mute_key, 0, 1) != 0;
    *looping = player_setting_read(key, player_loop_key, 1, 1) != 0;
    *volume = player_setting_read(key, player_volume_key, 100, 100);
    RegCloseKey(key);
  }
  MS_TRACE(SETTINGS_READY, 1, status, 0, 0);
  return true;
}

// Each user action updates only that preference. An older window closing
// later cannot overwrite another window's changes with a stale snapshot.
static bool player_setting_save(bool enabled, const wchar_t* name, DWORD value) {
  if (!enabled) return true;
  MS_TRACE(SETTINGS_SAVE, 0, 0, 0, 0);
  LSTATUS status = RegSetKeyValueW(HKEY_CURRENT_USER, player_settings_key, name, REG_DWORD,
                                   &value, sizeof value);
  MS_TRACE(SETTINGS_SAVED, status, 0, 0, 0);
  return status == ERROR_SUCCESS;
}

#endif
