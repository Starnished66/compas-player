#ifndef BOOT_CHECKPOINT_H
#define BOOT_CHECKPOINT_H

/* Notes how far startup got, to find out later where it stopped. Defined by each program (app/main.c). */
void boot_checkpoint(const char * step);

#endif
