#include <stdio.h>

long x29rst(void);
long x29mix(void);
long gccmix(void);

int main()
{
    /* repro 1: store through x29 at its own depth, reload the same byte
       through sp after the `mov sp, x29` reset: 118 */
    printf("rst=%ld\n", x29rst());
    /* repro 2: the same physical byte written via x29 and read via sp, each
       at its own depth, with consistent arithmetic: 118 */
    printf("mix=%ld\n", x29mix());
    /* gcc-idiom mixed spellings (establishment at the deepest sp): 118 */
    printf("gcc=%ld\n", gccmix());
    return 0;
}
