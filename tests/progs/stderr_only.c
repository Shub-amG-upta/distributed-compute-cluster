/* Writes only to stderr: proves stderr is captured into output.log too. */
#include <stdio.h>

int main(void)
{
    for (int i = 1; i <= 3; i++)
        fprintf(stderr, "stderr line %d\n", i);
    return 0;
}
