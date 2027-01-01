#include <stdio.h>

/* Recording to ffmpeg pipes is unavailable in a 3DS homebrew app. */
FILE *popen(const char *command, const char *mode) { (void)command; (void)mode; return NULL; }
int pclose(FILE *stream) { (void)stream; return -1; }
