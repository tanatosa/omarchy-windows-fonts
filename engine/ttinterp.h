/* ttinterp: TrueType bytecode interpreter (DirectWrite-compatible). */
#pragma once
#include <stdint.h>

/* Tags stored in the graphics-state function-pointer fields.  They identify
 * which scale / round / move / project / CVT behaviour is selected and are
 * compared, never called. */
enum {
    TTI_F_SCALE_SHIFT = 1,
    TTI_F_SCALE_DIV,
    TTI_F_SCALE_FIXMUL,
    TTI_F_INTERP,
    TTI_F_GETCVT,
    TTI_F_GETCVT_STRETCH,
    TTI_F_GETSW,
    TTI_F_GETSW_STRETCH,
    TTI_F_CVTADJ,
    TTI_F_CVTADJ_STRETCH,
    TTI_F_RTDG,
    TTI_F_RDTG,
    TTI_F_RUTG,
    TTI_F_RTG,
    TTI_F_RTHG,
    TTI_F_ROFF,
    TTI_F_SROUND,
    TTI_F_S45ROUND,
    TTI_F_C_RTDG,
    TTI_F_C_RDTG,
    TTI_F_C_RUTG,
    TTI_F_C_RTG,
    TTI_F_C_RTHG,
    TTI_F_C_ROFF,
    TTI_F_MOVE_X,
    TTI_F_MOVE_Y,
    TTI_F_MOVE_GEN,
    TTI_F_PROJ_X,
    TTI_F_PROJ_Y,
    TTI_F_PROJ_GEN,
    TTI_F_OPROJ_DUAL,
};
#define TTI_FN(id) ((void *)(uintptr_t)(id))

void tti_standalone(void);  /* install the dispatch table (call once) */
int tti_execute_c(const uint8_t *twil, const uint8_t *glyph, const uint8_t *start, const uint8_t *end, uint8_t *G);
/* Optional hooks, called just before / after each program runs (LGS built). */
extern void (*tti_exec_hook)(void *lgs, const uint8_t *start, const uint8_t *end);
extern void (*tti_exec_post_hook)(void *lgs, const uint8_t *start, const uint8_t *end);
/* debug: called before every instruction */
extern void (*tti_step_hook)(void *g, const uint8_t *ip, int op);
