/* extern declarations across translation units: none of these may turn
 * into a definition here (the definitions are in extra/extern_multi.c) */
#include <ulibc.h>

extern int shared_scalar;
extern const int shared_arr[4];
extern const char shared_text[];
int shared_scalar_next(void);

/* a tentative definition and a static stay in this unit */
int own_counter;
static int own_static = 7;

/* extern declaration, then the definition in this unit */
extern int defined_below;
int defined_below = 3;

/* extern declaration of an array with an initializer: a definition */
extern const char defined_here[];
const char defined_here[] = "here";

/* block-scope extern of an object defined in the other unit */
static int via_block(void) {
    extern int shared_scalar;
    return shared_scalar * 2;
}

int main(void) {
    printf("scalar=%d\n", shared_scalar);
    printf("arr=%d %d\n", shared_arr[0], shared_arr[3]);
    printf("text=%s\n", shared_text);
    int next = shared_scalar_next();
    printf("next=%d %d\n", next, shared_scalar);
    printf("block=%d\n", via_block());
    printf("own=%d %d\n", own_counter, own_static);
    printf("below=%d here=%s\n", defined_below, defined_here);
    return 0;
}
