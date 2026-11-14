/* One device-control call on a serial port: read its settings (DCMD_CHR_TCGETATTR, through tcgetattr). */
#include <fcntl.h>
#include <stdio.h>
#include <termios.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    struct termios t;
    int fd = open(argc > 1 ? argv[1] : "/dev/ser1", O_RDWR | O_NOCTTY);

    if (fd == -1) { perror("open"); return 1; }
    if (tcgetattr(fd, &t)) { perror("tcgetattr"); return 1; }
    printf("in %lu out %lu cflag %#lx lflag %#lx\n", (unsigned long)cfgetispeed(&t), (unsigned long)cfgetospeed(&t),
           (unsigned long)t.c_cflag, (unsigned long)t.c_lflag);
    return 0;
}
