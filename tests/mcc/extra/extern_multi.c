/* The other translation unit of extern_multi.c: it defines what the test
 * file only declares.  Compiled with gcc; an extern declaration in the
 * object under test must leave these symbols undefined there, or this link
 * fails with duplicate symbols. */

int shared_scalar = 41;

const int shared_arr[4] = {1, 2, 3, 4};

int shared_scalar_next(void) {
    shared_scalar++;
    return shared_scalar;
}

const char shared_text[] = "shared";
