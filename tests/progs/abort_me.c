/* Calls abort(): dies with SIGABRT. */
#include <stdio.h>
#include <stdlib.h>

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("calling abort()\n");
    abort();
}
