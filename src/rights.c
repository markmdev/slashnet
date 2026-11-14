#include <errno.h>
#include <secpol/secpol.h>
#include <sys/neutrino.h>
#include <sys/procmgr.h>

#include "rights.h"

int rights_give_up(const unsigned *abilities, int count)
{
    int i;

    if (secpol_transition_type(NULL, NULL, 0) == 0) return 0;
    if (errno != ENOTSUP) return -1;
    for (i = 0; i < count; i++) {
        if (procmgr_ability(0, PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK | abilities[i], PROCMGR_AID_EOL) != EOK) return -1;
    }
    return 0;
}
