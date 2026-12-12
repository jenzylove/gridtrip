/* GridTrip: policy defined write permissions, see gt_secpol.h. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <secpol/secpol.h>

#include "gt_secpol.h"
#include "gt_rt.h"

typedef struct {
    const char *cls, *perm;     /* custom class and permission in the policy */
    const char *what;           /* plain words for the refusal */
    int looked_up;
    secpol_permission_t *p;
} gt_perm_t;

static gt_perm_t perm_relay_settings = { "gt_relay", "settings", "change relay settings", 0, NULL };
static gt_perm_t perm_relay_reset    = { "gt_relay", "reset", "reset the relay lockout", 0, NULL };
static gt_perm_t perm_breaker_op     = { "gt_breaker", "operate", "operate the breaker", 0, NULL };
static gt_perm_t perm_plant_reset    = { "gt_plant", "reset", "reset the plant (it closes both breakers)", 0, NULL };
static gt_perm_t perm_plant_jam      = { "gt_plant", "jam", "jam or free the breaker mechanism", 0, NULL };

/* Checks the client of the current message against one permission, with the
 * resource manager's own type as the object type. */
static int check(gt_perm_t *g, const struct _msg_info *info, char *why, int why_len)
{
    if (!g->looked_up) {
        /* flags 0: without a policy libsecpol allows root clients only */
        g->p = secpol_get_permission(NULL, g->cls, g->perm, 0);
        g->looked_up = 1;
        if (!g->p) GT_LOGW("secpol_get_permission %s %s: %s", g->cls, g->perm, strerror(errno));
    }
    if (g->p && secpol_check_permission(info, secpol_type_id(), g->p) == 0) return 0;
    snprintf(why, (size_t)why_len, "The security policy does not let this user %s.", g->what);
    GT_LOGW("denied %s:%s to pid %d", g->cls, g->perm, (int)info->pid);
    return EPERM;
}

int gt_secpol_gate_relay(const struct _msg_info *info, const char *line, char *why, int why_len)
{
    /* reset_lockout needs gt_relay:reset; every other line (set ...) needs
     * gt_relay:settings, so an unknown command never slips through */
    if (!strcmp(line, "reset_lockout")) return check(&perm_relay_reset, info, why, why_len);
    return check(&perm_relay_settings, info, why, why_len);
}

int gt_secpol_gate_breaker(const struct _msg_info *info, const char *line, char *why, int why_len)
{
    (void)line;     /* every breaker write is an operator command */
    return check(&perm_breaker_op, info, why, why_len);
}

int gt_secpol_gate_plant(const struct _msg_info *info, const char *line, char *why, int why_len)
{
    /* reset closes both modelled breakers (even in a lockout) and jam stops
     * the feeder breaker from opening: operator only. fault, inrush, load,
     * clear and stats_reset are the simulation's test inputs and stay open. */
    if (!strcmp(line, "reset")) return check(&perm_plant_reset, info, why, why_len);
    if (!strncmp(line, "jam", 3) && (line[3] == 0 || line[3] == ' ' || line[3] == '\t'))
        return check(&perm_plant_jam, info, why, why_len);
    return 0;
}
