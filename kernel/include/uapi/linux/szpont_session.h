#ifndef SZPONT_SESSION_H
#define SZPONT_SESSION_H

/* Root session supervisors: scopes survive fork, exec, setpgid and setsid. */
#define PR_SZPONT_TERMINAL 0x535a5401
#define PR_SZPONT_LOGIN    0x535a5402
#define PR_SZPONT_REVOKE   0x535a5403
/* Own a non-nestable subtree of future children; kill it on supervisor exit. */
#define PR_SZPONT_SUPERVISE 0x535a5404
#define PR_SZPONT_DRAIN     0x535a5405

#endif
