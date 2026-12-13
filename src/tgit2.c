#include <git2.h>
#include <tcl.h>
#include <string.h>

/* libgit2 expects NUL-terminated, standard UTF-8 on every platform. */
static int utf8_string(Tcl_Interp *interp, Tcl_Encoding utf8, Tcl_Obj *obj, Tcl_DString *buffer)
{
#if TCL_MAJOR_VERSION >= 9
    Tcl_Size length;
#else
    int length;
#endif
    const char *value = Tcl_GetStringFromObj(obj, &length);
    Tcl_UtfToExternalDString(utf8, value, length, buffer);
    if (memchr(Tcl_DStringValue(buffer), 0, Tcl_DStringLength(buffer))) {
        Tcl_SetObjResult(interp, Tcl_NewStringObj("unexpected NUL in clone argument", -1));
        return TCL_ERROR;
    }
    return TCL_OK;
}

static int git_failure(Tcl_Interp *interp)
{
    const git_error *error = git_error_last();
    Tcl_SetObjResult(interp, Tcl_ObjPrintf("libgit2: %s", error ? error->message : "clone failed"));
    Tcl_SetErrorCode(interp, "TGIT2", "CLONE", NULL);
    return TCL_ERROR;
}

static int clone_cmd(ClientData data, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
    git_clone_options options = GIT_CLONE_OPTIONS_INIT;
    git_repository *repo = NULL;
    Tcl_Encoding utf8;
    Tcl_DString url, path;
    Tcl_Obj *destination;
    int result = TCL_ERROR;
    (void)data;

    if (objc == 5 && strcmp(Tcl_GetString(objv[1]), "-depth") == 0) {
        if (Tcl_GetIntFromObj(interp, objv[2], &options.fetch_opts.depth) != TCL_OK)
            return TCL_ERROR;
        if (options.fetch_opts.depth < 1) {
            Tcl_SetObjResult(interp, Tcl_NewStringObj("depth must be a positive integer", -1));
            return TCL_ERROR;
        }
        /* The local copy optimization would silently copy the full history. */
        options.local = GIT_CLONE_NO_LOCAL;
    } else if (objc != 3) {
        Tcl_WrongNumArgs(interp, 1, objv, "?-depth count? url directory");
        return TCL_ERROR;
    }
    destination = Tcl_FSGetNormalizedPath(interp, objv[objc - 1]);
    if (!destination) return TCL_ERROR;
    utf8 = Tcl_GetEncoding(interp, "utf-8");
    if (!utf8) return TCL_ERROR;
    Tcl_DStringInit(&url);
    Tcl_DStringInit(&path);
    if (utf8_string(interp, utf8, objv[objc - 2], &url) == TCL_OK &&
        utf8_string(interp, utf8, destination, &path) == TCL_OK) {
        if (git_clone(&repo, Tcl_DStringValue(&url), Tcl_DStringValue(&path), &options) == 0)
            result = TCL_OK;
        else
            result = git_failure(interp);
        git_repository_free(repo);
    }
    Tcl_DStringFree(&path);
    Tcl_DStringFree(&url);
    Tcl_FreeEncoding(utf8);
    return result;
}

/* These settings are shared by all libgit2 users in a process. Configure
 * them once in the launcher before creating workers, never per transfer. */
static int limits_cmd(ClientData data, Tcl_Interp *interp, int objc, Tcl_Obj *const objv[])
{
    int values[3];
    (void)data;
    if (objc != 4) {
        Tcl_WrongNumArgs(interp, 1, objv, "connectMs ioMs maxObjectBytes");
        return TCL_ERROR;
    }
    for (int i = 0; i < 3; i++) {
        if (Tcl_GetIntFromObj(interp, objv[i+1], &values[i]) != TCL_OK) return TCL_ERROR;
        if (values[i] <= 0) {
            Tcl_SetObjResult(interp, Tcl_NewStringObj("limits must be positive", -1));
            return TCL_ERROR;
        }
    }
    if (git_libgit2_opts(GIT_OPT_SET_SERVER_CONNECT_TIMEOUT, values[0]) < 0 ||
        git_libgit2_opts(GIT_OPT_SET_SERVER_TIMEOUT, values[1]) < 0 ||
        git_libgit2_opts(GIT_OPT_SET_PACK_MAX_OBJECT_SIZE, (size_t)values[2]) < 0) {
        Tcl_SetObjResult(interp, Tcl_NewStringObj("could not configure libgit2 limits", -1));
        Tcl_SetErrorCode(interp, "TGIT2", "LIMITS", NULL);
        return TCL_ERROR;
    }
    return TCL_OK;
}

void tgit2_register_workspace(Tcl_Interp *interp);

static void release_git(ClientData data, Tcl_Interp *interp)
{
    (void)data;
    (void)interp;
    git_libgit2_shutdown();
}

DLLEXPORT int Tgit2_Init(Tcl_Interp *interp)
{
#if TCL_MAJOR_VERSION >= 9
    if (!Tcl_InitStubs(interp, "9.0", 0)) return TCL_ERROR;
#else
    if (!Tcl_InitStubs(interp, "8.6", 0)) return TCL_ERROR;
#endif
    if (!Tcl_CreateNamespace(interp, "::tgit2", NULL, NULL)) return TCL_ERROR;
    if (git_libgit2_init() < 0) return git_failure(interp);
    Tcl_CallWhenDeleted(interp, release_git, NULL);
    Tcl_CreateObjCommand(interp, "::tgit2::limits", limits_cmd, NULL, NULL);
    tgit2_register_workspace(interp);
    Tcl_CreateObjCommand(interp, "::tgit2::clone", clone_cmd, NULL, NULL);
    return Tcl_PkgProvide(interp, "tgit2", PACKAGE_VERSION);
}
