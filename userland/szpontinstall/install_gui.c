#include <X11/Xlib.h>
#include <stdbool.h>
#include <stdio.h>

/* Native event filter for the installer window, before SzpontUI dispatch. */
bool install_gui_filter(const void *native_event, unsigned long window, const char *path) {
    const XEvent *event = native_event;
    if (event->type == MapNotify && event->xmap.window == window && !event->xmap.send_event) {
        XSetInputFocus(event->xmap.display, window, RevertToParent, CurrentTime);
        XFlush(event->xmap.display);
        fprintf(stderr, "GUI ready %s\n", path);
    }
    return (event->type == KeyPress || event->type == KeyRelease ||
            event->type == ButtonPress || event->type == ButtonRelease) && event->xany.send_event;
}
