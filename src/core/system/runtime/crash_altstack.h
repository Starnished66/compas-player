#ifndef CRASH_ALTSTACK_H
#define CRASH_ALTSTACK_H

/* Call at the start of a thread, so a crash is logged even when the thread ran out of stack.
 * Defined in main.c. Weak because helpers and tests may link a module without it: check it first
 * in code that they use. */
void install_thread_crash_altstack(void) __attribute__((weak));

#endif
