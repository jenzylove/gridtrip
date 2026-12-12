/* GridTrip: graded settings of the two relay sectionalised feeder. Reasoning in coord.h. */
#include "coord.h"

void gt_coord_settings_r1(gt_settings_t *s)
{
    gt_settings_default(s);
    s->en50 = 1; s->pickup50_a = 3000.0f; s->delay50_ns = 0;
    s->en51 = 1; s->pickup51_a = 400.0f; s->curve = GT_CURVE_SI; s->tms = 0.125f;
    s->en50bf = 1;
    s->en79 = 0;
}

void gt_coord_settings_r2(gt_settings_t *s)
{
    gt_settings_default(s);
    s->en50 = 1; s->pickup50_a = 1500.0f; s->delay50_ns = 0;
    s->en51 = 1; s->pickup51_a = 250.0f; s->curve = GT_CURVE_SI; s->tms = 0.05f;
    s->en50bf = 0;
    s->en79 = 0;
}
