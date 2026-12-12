// SPDX-License-Identifier: GPL-2.0-only
#include <stdio.h>
#include <unistd.h>

int main(void)
{
    puts("Mocha RAM diagnostic: PID 1 started. No rootfs mounted by init.");
    puts("Hold Power for 10-15 seconds to switch off.");
    fflush(stdout);
    for (;;)
        pause();
}
