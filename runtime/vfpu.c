/* out-of-line VFPU interpreter (see vfpu_impl.h) */
#define SO1_VFPU_OUTOFLINE
#include "runtime.h"
#include "vfpu_impl.h"

void vfpu_exec(Ctx *c, uint32_t w, uint32_t at) { vfpu_op(c, w, at); }
