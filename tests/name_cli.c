/* Sends a service its own message: name_cli <path or name> <number> <text>. A name with no slash is looked up with name_open(). */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include "name_msg.h"

int main(int argc, char **argv)
{
    struct ask q = { .type = ASK };
    struct answer a;
    long status;
    int fd;

    if (argc < 4) { fprintf(stderr, "usage: %s path-or-name number text\n", argv[0]); return 2; }
    if ((fd = strchr(argv[1], '/') ? open(argv[1], O_RDWR) : name_open(argv[1], 0)) == -1) { perror("open"); return 1; }
    q.number = atoi(argv[2]);
    strncpy(q.text, argv[3], sizeof q.text - 1);
    if ((status = MsgSend(fd, &q, sizeof q, &a, sizeof a)) == -1) { perror("MsgSend"); return 1; }
    printf("status %ld, number %d, text \"%s\"\n", status, a.number, a.text);
    return 0;
}
