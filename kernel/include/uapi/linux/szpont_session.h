#ifndef SZPONT_SESSION_H
#define SZPONT_SESSION_H

/* Root session supervisors: scopes survive fork, exec, setpgid and setsid. */
#define PR_SZPONT_TERMINAL 0x535a5401
#define PR_SZPONT_LOGIN    0x535a5402
#define PR_SZPONT_REVOKE   0x535a5403

#endif
