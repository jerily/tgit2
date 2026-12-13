#ifndef TGIT2_COMMAND_H
#define TGIT2_COMMAND_H

#include <git2.h>
#include <tcl.h>
#include <string.h>
#include <limits.h>

#if TCL_MAJOR_VERSION < 9
typedef int TgitSize;
#else
typedef Tcl_Size TgitSize;
#endif

enum { MAX_CALL_ARGS = 6 };
enum { EXTENDED_ERROR = 1, SEPARATE_WORKDIR = 2, BINARY_LAST = 4 };

typedef struct {
    Tcl_Interp *interp;
    Tcl_Encoding utf8;
    git_repository *repo;
    Tcl_Obj *const *obj;
    const char *arg[MAX_CALL_ARGS];
} Call;

typedef struct {
    const char *name;
    const char *usage;
    int count;
    int (*function)(Call *c);
    unsigned int flags;
} Command;

static inline int invalid(Tcl_Interp *interp, const char *message)
{
    Tcl_SetObjResult(interp, Tcl_NewStringObj(message, -1));
    return -1;
}

static inline void oid_result(Tcl_Interp *interp, const git_oid *id)
{
    char hex[GIT_OID_HEXSZ + 1];
    Tcl_SetObjResult(interp, Tcl_NewStringObj(git_oid_tostr(hex, sizeof(hex), id), -1));
}

static inline int parse_oid(Tcl_Interp *interp, git_oid *out, const char *hex)
{
    if (strlen(hex) != GIT_OID_HEXSZ || git_oid_fromstr(out, hex) < 0)
        return invalid(interp, "expected a full hexadecimal commit ID");
    return 0;
}

extern const Command tgit_history_commands[];
int tgit_set_ref(Call *c);
int tgit_list_refs(Call *c);
int tgit_set_head(Call *c);

#endif
