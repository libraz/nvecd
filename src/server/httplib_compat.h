/**
 * @file httplib_compat.h
 * @brief The one include of cpp-httplib
 */

#pragma once

#include <httplib.h>

// httplib pulls in glibc's nameser macros; drop the ones that collide with EventType.
#ifdef ADD
#undef ADD
#endif
#ifdef DELETE
#undef DELETE
#endif
