#ifndef SZPONT_INSTALL_SESSION_H
#define SZPONT_INSTALL_SESSION_H

/* Exit codes interpreted by the greeter according to the child it started.
 * The desktop can only request a fresh wizard. No disk or command is passed. */
enum { INSTALL_SESSION_POWER_OFF = 10, INSTALL_SESSION_START = 11 };

#endif
