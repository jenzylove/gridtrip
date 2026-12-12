/*
 * GridTrip: write permissions for the relay and breaker resource managers,
 * defined in the QNX security policy (security/gridtrip.policy).
 *
 * The policy declares two custom classes, one per resource manager:
 *
 *   class gt_relay   { settings reset };     settings: "set ..."  reset: "reset_lockout"
 *   class gt_breaker { operate };            operator breaker commands
 *   class gt_plant   { reset jam };          plant reset (closes both breakers), jam 0/1
 *
 * and grants them per client type, for example
 *
 *   allow gt_operator_t gt_relay_t : gt_relay { settings reset };
 *
 * The resource manager looks the permissions up once (secpol_get_permission)
 * and checks every write line against the client's type with
 * secpol_check_permission(&ctp->info, <own type>, perm). A refused line fails
 * the write with EPERM and a plain sentence for the panel.
 *
 * Without a security policy libsecpol falls back to: the client must be root
 * (or in the group named by SECPOL_gt_relay_settings_GID and friends), so the
 * normal, policy free deployment keeps working unchanged.
 */
#ifndef GT_SECPOL_H
#define GT_SECPOL_H

#include <sys/neutrino.h>

/* Write gate for gt_rm_set_gate(): 0 to allow the line, else an errno with
 * the reason in why. */
int gt_secpol_gate_relay(const struct _msg_info *info, const char *line, char *why, int why_len);
int gt_secpol_gate_plant(const struct _msg_info *info, const char *line, char *why, int why_len);
int gt_secpol_gate_breaker(const struct _msg_info *info, const char *line, char *why, int why_len);

#endif
