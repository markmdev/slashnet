#include <stdint.h>

#define NAME "fwdtest"
#define ASK  0x2001     /* above the io range, as a program's own message types are */

struct ask    { uint16_t type; uint16_t pad; int32_t number; char text[32]; };
struct answer { int32_t number; char text[32]; };
