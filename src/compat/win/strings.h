#pragma once

// <strings.h> for MSVC, which has the same two functions under other names.
// Only on the include path in Windows builds (see CMakeLists.txt), so the
// shared sources can keep including <strings.h> as on macOS.

#include <string.h>

#ifndef strcasecmp
#define strcasecmp _stricmp
#endif
#ifndef strncasecmp
#define strncasecmp _strnicmp
#endif
