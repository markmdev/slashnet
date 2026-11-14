/*
 * A service registered by name, the way QNX programs offer one: name_attach("fwdtest"). It takes its
 * own message type, doubles the number and upper-cases the text, and says what priority each message came at.
 */
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <sys/dispatch.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>

#include "name_msg.h"

int main(void)
{
    name_attach_t *att = name_attach(NULL, NAME, 0);
    union { uint16_t type; struct _pulse pulse; struct ask ask; char room[512]; } m;

    if (!att) { perror("name_attach"); return 1; }
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (;;) {
        struct _msg_info info;
        rcvid_t rcvid = MsgReceive(att->chid, &m, sizeof m, &info);

        if (rcvid == -1) { perror("MsgReceive"); return 1; }
        if (rcvid == 0) continue;                                   /* a pulse: a client went away */
        if (m.type == _IO_CONNECT) { MsgReply(rcvid, EOK, NULL, 0); continue; }
        if (m.type >= _IO_BASE && m.type <= _IO_MAX) { MsgError(rcvid, ENOSYS); continue; }
        if (m.type == ASK) {
            struct answer a = { .number = m.ask.number * 2 };
            size_t i;
            for (i = 0; i + 1 < sizeof a.text && m.ask.text[i]; i++) a.text[i] = (char)toupper((unsigned char)m.ask.text[i]);
            printf("got %d \"%s\" at priority %d\n", m.ask.number, m.ask.text, info.priority);
            MsgReply(rcvid, 7, &a, sizeof a);
        } else MsgError(rcvid, ENOSYS);
    }
}
