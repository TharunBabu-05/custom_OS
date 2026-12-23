#ifndef OUROS_TERMIOS_H
#define OUROS_TERMIOS_H
typedef unsigned tcflag_t;
typedef unsigned char cc_t;
#define NCCS 2
#define VMIN 0
#define VTIME 1
#define ECHO 1u
#define ICANON 2u
#define ISIG 4u
#define OPOST 8u
#define TCSANOW 0
#define TCSADRAIN 1
#define TCSAFLUSH 2
struct termios {
    tcflag_t c_iflag, c_oflag, c_cflag, c_lflag;
    cc_t c_cc[NCCS];
};
int tcgetattr(int, struct termios *);
int tcsetattr(int, int, const struct termios *);
void cfmakeraw(struct termios *);
#endif
