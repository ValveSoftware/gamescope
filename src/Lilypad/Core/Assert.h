#include <Lilypad/Core/Log.h>

#ifdef assert
#undef assert
#endif

// assert.h sucks and always redefines it.
#define assert(x) lilypad_assert(x)
