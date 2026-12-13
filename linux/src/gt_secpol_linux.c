/*
 * GridTrip Linux build: src/qnx/common/gt_secpol.h on Linux. There is no QNX
 * security policy here; the gates do what libsecpol does on a QNX image that
 * boots without a policy (the Graviton3 QNX image): the client must be root.
 * The sockets are mode 0600 as well, so in practice only root connects.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/neutrino.h>

#include "gt_secpol.h"

static int root_only(const struct _msg_info *info, char *why, int why_len)
{
    if (info && info->uid == 0) return 0;
    snprintf(why, (size_t)why_len, "Only root may change this on the Linux build.");
    return EPERM;
}

int gt_secpol_gate_relay(const struct _msg_info *info, const char *line, char *why, int why_len)
{ (void)line; return root_only(info, why, why_len); }
int gt_secpol_gate_plant(const struct _msg_info *info, const char *line, char *why, int why_len)
{
    /* as on QNX: reset and jam are operator only, the test inputs stay open */
    if (!strcmp(line, "reset")) return root_only(info, why, why_len);
    if (!strncmp(line, "jam", 3) && (line[3] == 0 || line[3] == ' ' || line[3] == '\t')) return root_only(info, why, why_len);
    return 0;
}
int gt_secpol_gate_breaker(const struct _msg_info *info, const char *line, char *why, int why_len)
{ (void)line; return root_only(info, why, why_len); }
