/* static globals, extern declarations, internal linkage */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

/* externally visible definition */
int shared_counter = 5;

/* static definition: internal linkage, still addressable */
static int private_counter = 50;

/* definition, then extern re-declaration in the same TU */
int later_defined = 77;
extern int later_defined;

/* extern declaration of an earlier definition */
extern int shared_counter;

/* extern declaration inside function scope */
static int use_extern_local(void) {
    extern int shared_counter;
    return shared_counter * 2;
}

/* extern block */
extern int later_defined;
extern int shared_counter;
extern int private_counter;          /* fine: extern decl of static */

/* static function used before defined */
static int chain2(int x);
static int chain1(int x) {
    return chain2(x) + 1;
}
static int chain2(int x) {
    return x * 2;
}

/* static table */
static const int lookup[5] = {2, 3, 5, 7, 11};

int main(void) {
    pi("sc", shared_counter);
    pi("pc", private_counter);
    pi("ld", later_defined);
    pi("el", use_extern_local());

    shared_counter += 10;
    pi("sc2", shared_counter);
    private_counter *= 2;
    pi("pc2", private_counter);
    later_defined = -1;
    pi("ld2", later_defined);

    pi("c1", chain1(9));
    pi("look", lookup[0] * lookup[4]);
    pi("look2", lookup[3]);

    /* address equality of extern-declared object */
    pi("addr", (long)(sizeof shared_counter == sizeof later_defined));
    pi("addr2", *(&later_defined));
    pi("addr3", *(&private_counter));
    pi("addr4", lookup[2]);
    return 0;
}
