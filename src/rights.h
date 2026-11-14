#ifndef RIGHTS_H
#define RIGHTS_H

/*
 * Gives up, for good, the rights a program needed only to start. Under a QNX security policy the process switches to
 * its "run" type, which the policy gives none of them. On a machine with no policy it denies and locks the listed
 * abilities itself. Returns 0, or -1 if the rights could not be given up.
 */
int rights_give_up(const unsigned *abilities, int count);

#endif
