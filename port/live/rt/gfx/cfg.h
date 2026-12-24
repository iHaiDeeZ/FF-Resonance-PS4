// Compatibility shim for the ported TotK NVN front end: TotK's settings (cfg.c, TOTK_* variables with totk.ini behind
// them). Here a setting is only its environment variable: TOTK_X is read as FF_X (gfx_compat.c cfg_get).
#pragma once
const char *cfg_get(const char *name);    // getenv of FF_<name without TOTK_>; NULL when unset
const char *cfg_value(const char *name);  // as cfg_get ("" when unset)
int cfg_int(const char *name);
int cfg_bool(const char *name);
