#ifdef __ANDROID__	/* the NDK already has it */
#include <linux/types.h>
#else
/* For QEMU all types are already defined via osdep.h, so this
 * header does not need to do anything.
 */
#endif
