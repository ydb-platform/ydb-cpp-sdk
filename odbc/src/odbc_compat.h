#pragma once

#ifdef _WIN32
#include <windows.h>
#endif

#include <sql.h>
#include <sqlext.h>

#ifdef _WIN32
#include <util/system/win_undef.h>
#endif

// ODBC headers expose this generic macro, which collides with SDK identifiers.
#ifdef EXPORT
#undef EXPORT
#endif
