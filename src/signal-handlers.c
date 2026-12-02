#include <stddef.h>
#include <unistd.h>
#include <assert.h>
#include <stdatomic.h>

#include "state.h"
#include "signal-handlers.h"


// TODO: Maybe a separate signal struct to keep this more sanitary, at least if
// we start adding more handlers/touching more state.


void
sig_grab_focus(int signal_number)
{
#ifndef NDEBUG // TODO: debug wrapper for write()
    static const char prefix[] = "SIGNAL HANDLER: ";
    write(STDOUT_FILENO, prefix, sizeof(prefix) - 1);
    write(STDOUT_FILENO, __func__, sizeof(__func__) - 1);
    write(STDOUT_FILENO, "\n", 1);
#endif

    g_state.sig_focus_requested = true;
}

