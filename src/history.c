#include "command.h"
#include <git2/sys/repository.h>
#include <time.h>

static Tcl_Obj *text(Call *c, const char *value, int len)
{
    Tcl_DString utf;
    Tcl_ExternalToUtfDString(c->utf8, value, len, &utf);
    Tcl_Obj *result = Tcl_NewStringObj(Tcl_DStringValue(&utf), Tcl_DStringLength(&utf));
    Tcl_DStringFree(&utf);
    return result;
}

static Tcl_Obj *hex_id(const git_oid *id)
{
    char hex[GIT_OID_HEXSZ + 1];
    return Tcl_NewStringObj(git_oid_tostr(hex, sizeof(hex), id), -1);
}

static void field(Tcl_Obj *row, const char *key, Tcl_Obj *value)
{
    Tcl_DictObjPut(NULL, row, Tcl_NewStringObj(key, -1), value);
}

static int positive(Call *c, int index, int *out)
{
    if (Tcl_GetIntFromObj(c->interp, c->obj[index], out) != TCL_OK) return -1;
    return *out > 0 ? 0 : invalid(c->interp, "expected a positive integer limit");
}

/* Resolve only literal references or complete IDs. Peel annotated tags, including
 * nested tags, and reject tags pointing to a tree or blob. */
static int peel(git_oid *id, git_repository *repo)
{
    git_object *object = NULL, *commit = NULL;
    int rc = git_object_lookup(&object, repo, id, GIT_OBJECT_ANY);
    if (!rc) rc = git_object_peel(&commit, object, GIT_OBJECT_COMMIT);
    if (!rc) git_oid_cpy(id, git_object_id(commit));
    git_object_free(commit);
    git_object_free(object);
    return rc;
}

static int resolve(Call *c)
{
    git_oid id;
    const char *name = c->arg[1];
    int rc = 0;
    if (strlen(name) != GIT_OID_HEXSZ || git_oid_fromstr(&id, name) < 0)
        rc = git_reference_name_to_id(&id, c->repo, name);
    if (!rc) rc = peel(&id, c->repo);
    if (!rc) oid_result(c->interp, &id);
    return rc;
}

int tgit_set_ref(Call *c)
{
    git_oid id;
    git_reference *ref = NULL;
    git_commit *commit = NULL;
    if (!git_repository_is_bare(c->repo) || strncmp(c->arg[1], "refs/", 5))
        return invalid(c->interp, "expected a full reference in a bare repository");
    int rc = parse_oid(c->interp, &id, c->arg[2]);
    if (!rc) rc = git_commit_lookup(&commit, c->repo, &id);
    if (!rc) rc = git_reference_create(&ref, c->repo, c->arg[1], &id, 1, NULL);
    git_commit_free(commit);
    git_reference_free(ref);
    return rc;
}

int tgit_set_head(Call *c)
{
    git_oid id;
    if (!git_repository_is_bare(c->repo) || strncmp(c->arg[1], "refs/heads/", 11))
        return invalid(c->interp, "expected a local branch in a bare repository");
    int rc = git_reference_name_to_id(&id, c->repo, c->arg[1]);
    return rc ? rc : git_repository_set_head(c->repo, c->arg[1]);
}

int tgit_list_refs(Call *c)
{
    git_reference_iterator *it = NULL;
    git_reference *ref;
    int rc = git_reference_iterator_new(&it, c->repo);
    if (rc < 0) return rc;
    Tcl_Obj *result = Tcl_NewDictObj();
    Tcl_IncrRefCount(result);
    while ((rc = git_reference_next(&ref, it)) == 0) {
        const git_oid *id = git_reference_target(ref);
        if (id) Tcl_DictObjPut(NULL, result, text(c, git_reference_name(ref), -1), hex_id(id));
        git_reference_free(ref);
    }
    if (rc == GIT_ITEROVER) {
        Tcl_SetObjResult(c->interp, result);
        rc = 0;
    }
    Tcl_DecrRefCount(result);
    git_reference_iterator_free(it);
    return rc;
}

typedef struct {
    size_t bytes;
    time_t deadline;
    int exceeded;
    const char *url;
    const char *username, *password;
    int attempted;
} Budget;

/* Only respond to a single password challenge at the original HTTPS URL.
 * Read credentials from a caller variable so the command line stays clean. */
static int acquire(git_credential **out, const char *url, const char *user,
                   unsigned int types, void *payload)
{
    Budget *budget = payload;
    (void)user;
    if (!budget->username || budget->attempted || !url || strcmp(url, budget->url) ||
        !(types & GIT_CREDENTIAL_USERPASS_PLAINTEXT)) return GIT_EAUTH;
    budget->attempted = 1;
    return git_credential_userpass_plaintext_new(out, budget->username, budget->password);
}

static int credentials(Call *c, Budget *budget, int index)
{
    const char *url = c->arg[1];
    if (strncmp(url, "https://", 8) || !url[8] || strpbrk(url, "@?#\\ \t\n\r"))
        return invalid(c->interp, "expected a clean HTTPS URL");
    budget->url = url;
    if (!*c->arg[index]) return 0;
    Tcl_Obj *pair = Tcl_ObjGetVar2(c->interp, c->obj[index], NULL, 0);
    Tcl_Obj **items;
    TgitSize count;
    if (!pair || Tcl_ListObjGetElements(NULL, pair, &count, &items) != TCL_OK || count != 2)
        return invalid(c->interp, "expected a credential pair");
    budget->username = Tcl_GetString(items[0]);
    budget->password = Tcl_GetString(items[1]);
    if (!*budget->username || !*budget->password || strchr(budget->username, ':') ||
        strpbrk(budget->username, "\r\n") || strpbrk(budget->password, "\r\n"))
        return invalid(c->interp, "invalid credentials");
    return 0;
}

static int progress(const git_indexer_progress *stats, void *payload)
{
    Budget *budget = payload;
    if (stats->received_bytes > budget->bytes || time(NULL) >= budget->deadline) {
        budget->exceeded = 1;
        return -1;
    }
    return 0;
}

/* Look up exactly one advertised head or tag before constructing a refspec.
 * Do not interpret caller text as a refspec, pattern or destination. */
static int select_ref(Call *c, git_remote *remote, git_buf *branch,
                      const char **name, git_oid *id)
{
    const git_remote_head **heads;
    size_t count;
    const char *requested = c->arg[2];
    int rc, valid;
    if (!strcmp(requested, "HEAD")) {
        if ((rc = git_remote_default_branch(branch, remote)) < 0) return rc;
        requested = branch->ptr;
    }
    if (strlen(requested) == GIT_OID_HEXSZ && !git_oid_fromstr(id, requested)) {
        *name = requested;
        return 0;
    }
    if ((rc = git_remote_ls(&heads, &count, remote)) < 0) return rc;
    for (size_t i = 0; i < count; i++) {
        const char *full = heads[i]->name;
        size_t prefix;
        if (!strncmp(full, "refs/heads/", 11)) prefix = 11;
        else if (!strncmp(full, "refs/tags/", 10)) prefix = 10;
        else continue;
        if (strcmp(full, requested) && (!strncmp(requested, "refs/", 5) ||
                                        strcmp(full + prefix, requested))) continue;
        if (git_reference_name_is_valid(&valid, full) < 0 || !valid) continue;
        if (*name) return invalid(c->interp, "ambiguous remote reference");
        *name = full;
        git_oid_cpy(id, &heads[i]->oid);
    }
    return *name ? 0 : invalid(c->interp, "remote reference unavailable");
}

/* Single-reference download. Only the object database and shallow boundary change.
 * The caller decides which local reference, if any, to advance. */
static int transfer(Call *c, int probe, int auth)
{
    git_remote *remote = NULL;
    git_config *config = NULL;
    git_remote_create_options create = GIT_REMOTE_CREATE_OPTIONS_INIT;
    git_remote_connect_options connect = GIT_REMOTE_CONNECT_OPTIONS_INIT;
    git_fetch_options opts = GIT_FETCH_OPTIONS_INIT;
    git_buf branch = GIT_BUF_INIT;
    git_oid id;
    const char *name = NULL;
    int bytes = 1, seconds = 10, rc;
    if (!probe && (Tcl_GetIntFromObj(c->interp, c->obj[3], &opts.depth) != TCL_OK ||
        positive(c, 4, &bytes) < 0 || positive(c, 5, &seconds) < 0)) return -1;
    if (opts.depth < 0) return invalid(c->interp, "depth cannot be negative");
    Budget budget = {.bytes = (size_t)bytes, .deadline = time(NULL) + seconds};
    if (auth) {
        if (credentials(c, &budget, probe ? 2 : 6) < 0) return -1;
        connect.callbacks.credentials = opts.callbacks.credentials = acquire;
        connect.callbacks.payload = &budget;
    }
    create.repository = c->repo;
    create.flags = GIT_REMOTE_CREATE_SKIP_INSTEADOF;
    connect.follow_redirects = opts.follow_redirects = GIT_REMOTE_REDIRECT_NONE;
    connect.proxy_opts.type = opts.proxy_opts.type = GIT_PROXY_NONE;
    opts.callbacks.transfer_progress = progress;
    opts.callbacks.payload = &budget;
    opts.download_tags = GIT_REMOTE_DOWNLOAD_TAGS_NONE;
    opts.update_fetchhead = 0;
    /* Use an empty configuration on this short-lived repository handle. */
    rc = git_config_new(&config);
    if (!rc) rc = git_repository_set_config(c->repo, config);
    if (!rc) rc = git_remote_create_with_opts(&remote, c->arg[1], &create);
    if (!rc) rc = git_remote_connect_ext(remote, GIT_DIRECTION_FETCH, &connect);
    if (probe) {
        if (!rc) rc = git_remote_default_branch(&branch, remote);
        if (!rc) Tcl_SetObjResult(c->interp, text(c, branch.ptr, -1));
        goto done;
    }
    if (!rc) rc = select_ref(c, remote, &branch, &name, &id);
    if (!rc) {
        char *source = (char *)name;
        git_strarray specs = {&source, 1};
        rc = git_remote_download(remote, &specs, &opts);
    }
    if (budget.exceeded || time(NULL) >= budget.deadline ||
        (!rc && git_remote_stats(remote)->received_bytes > budget.bytes))
        rc = invalid(c->interp, "fetch limit exceeded");
    if (!rc) rc = peel(&id, c->repo);
    if (!rc) {
        Tcl_Obj *result = Tcl_NewDictObj();
        field(result, "ref", text(c, name, -1));
        field(result, "id", hex_id(&id));
        Tcl_SetObjResult(c->interp, result);
    }
done:
    git_buf_dispose(&branch);
    git_remote_free(remote);
    git_config_free(config);
    if (rc && auth && budget.username && !budget.exceeded)
        return invalid(c->interp, "HTTPS Git operation failed");
    return rc;
}

static int fetch(Call *c) { return transfer(c, 0, 0); }
static int fetch_https(Call *c) { return transfer(c, 0, 1); }
static int probe_https(Call *c) { return transfer(c, 1, 1); }

static int tree_at(Call *c, const char *oid, git_tree **tree)
{
    git_oid id;
    git_commit *commit = NULL;
    int rc = parse_oid(c->interp, &id, oid);
    if (!rc) rc = git_commit_lookup(&commit, c->repo, &id);
    if (!rc) rc = git_commit_tree(tree, commit);
    git_commit_free(commit);
    return rc;
}

static const char *kind(git_filemode_t mode)
{
    switch (mode) {
        case GIT_FILEMODE_TREE: return "directory";
        case GIT_FILEMODE_BLOB:
        case GIT_FILEMODE_BLOB_EXECUTABLE: return "file";
        case GIT_FILEMODE_LINK: return "link";
        case GIT_FILEMODE_COMMIT: return "submodule";
        default: return "unknown";
    }
}

static int read_file(Call *c)
{
    git_tree *tree = NULL;
    git_tree_entry *entry = NULL;
    git_blob *blob = NULL;
    git_odb *odb = NULL;
    git_object_t type;
    size_t size;
    int limit;
    if (positive(c, 3, &limit) < 0) return -1;
    int rc = tree_at(c, c->arg[1], &tree);
    if (!rc) rc = git_tree_entry_bypath(&entry, tree, c->arg[2]);
    if (!rc && strcmp(kind(git_tree_entry_filemode(entry)), "file"))
        rc = invalid(c->interp, "expected a regular file");
    if (!rc) rc = git_repository_odb(&odb, c->repo);
    if (!rc) rc = git_odb_read_header(&size, &type, odb, git_tree_entry_id(entry));
    if (!rc && (type != GIT_OBJECT_BLOB || size > (size_t)limit))
        rc = invalid(c->interp, "blob limit exceeded");
    if (!rc) rc = git_blob_lookup(&blob, c->repo, git_tree_entry_id(entry));
    if (!rc && git_blob_rawsize(blob) != size)
        rc = invalid(c->interp, "inconsistent blob size");
    if (!rc) Tcl_SetObjResult(c->interp, Tcl_NewByteArrayObj(git_blob_rawcontent(blob), (int)size));
    git_odb_free(odb);
    git_blob_free(blob);
    git_tree_entry_free(entry);
    git_tree_free(tree);
    return rc;
}

typedef struct {
    Call *call;
    Tcl_Obj *rows;
    int recursive, remaining;
} Listing;

static int list_entry(const char *root, const git_tree_entry *entry, void *payload)
{
    Listing *listing = payload;
    if (--listing->remaining < 0) return -1;
    git_filemode_t mode = git_tree_entry_filemode(entry);
    Tcl_Obj *row = Tcl_NewDictObj();
    Tcl_Obj *path = text(listing->call, root, -1);
    Tcl_Obj *name = text(listing->call, git_tree_entry_name(entry), -1);
    Tcl_IncrRefCount(name);
    Tcl_AppendObjToObj(path, name);
    Tcl_DecrRefCount(name);
    field(row, "path", path);
    field(row, "type", Tcl_NewStringObj(kind(mode), -1));
    field(row, "mode", Tcl_NewIntObj(mode));
    field(row, "id", hex_id(git_tree_entry_id(entry)));
    Tcl_ListObjAppendElement(NULL, listing->rows, row);
    return !listing->recursive;
}

static int read_dir(Call *c)
{
    git_tree *root = NULL, *subtree = NULL;
    git_tree_entry *entry = NULL;
    Listing listing = {c};
    if (Tcl_GetBooleanFromObj(c->interp, c->obj[3], &listing.recursive) != TCL_OK ||
        positive(c, 4, &listing.remaining) < 0) return -1;
    int rc = tree_at(c, c->arg[1], &root);
    if (!rc && *c->arg[2]) {
        rc = git_tree_entry_bypath(&entry, root, c->arg[2]);
        if (!rc && git_tree_entry_filemode(entry) != GIT_FILEMODE_TREE)
            rc = invalid(c->interp, "expected a directory");
        if (!rc) rc = git_tree_lookup(&subtree, c->repo, git_tree_entry_id(entry));
    }
    if (!rc) {
        listing.rows = Tcl_NewListObj(0, NULL);
        Tcl_IncrRefCount(listing.rows);
        rc = git_tree_walk(subtree ? subtree : root, GIT_TREEWALK_PRE, list_entry, &listing);
        if (listing.remaining < 0) rc = invalid(c->interp, "directory entry limit exceeded");
        if (!rc) Tcl_SetObjResult(c->interp, listing.rows);
        Tcl_DecrRefCount(listing.rows);
    }
    git_tree_entry_free(entry);
    git_tree_free(subtree);
    git_tree_free(root);
    return rc;
}

typedef struct {
    Tcl_DString data;
    int limit, exceeded;
} Output;

static int append_bytes(void *buf, size_t size, void *payload)
{
    Output *out = payload;
    if (size > (size_t)(out->limit - Tcl_DStringLength(&out->data))) {
        out->exceeded = 1;
        return -1;
    }
    Tcl_DStringAppend(&out->data, buf, (int)size);
    return 0;
}

static int patch_line(const git_diff_delta *delta, const git_diff_hunk *hunk,
                      const git_diff_line *line, void *payload)
{
    (void)delta;
    (void)hunk;
    char origin = line->origin;
    if ((origin == '+' || origin == '-' || origin == ' ') && append_bytes(&origin, 1, payload))
        return -1;
    return append_bytes((void *)line->content, line->content_len, payload);
}

static int diff_tree(Call *c)
{
    git_tree *from = NULL, *to = NULL;
    git_diff *diff = NULL;
    git_diff_options opts = GIT_DIFF_OPTIONS_INIT;
    Output out = {0};
    int limit;
    if (positive(c, 4, &limit) < 0 || positive(c, 5, &out.limit) < 0) return -1;
    int patch = !strcmp(c->arg[3], "patch");
    if (!patch && strcmp(c->arg[3], "files"))
        return invalid(c->interp, "expected files or patch");
    opts.flags = GIT_DIFF_INCLUDE_TYPECHANGE;
    opts.max_size = out.limit;
    int rc = tree_at(c, c->arg[1], &from);
    if (!rc) rc = tree_at(c, c->arg[2], &to);
    if (!rc) rc = git_diff_tree_to_tree(&diff, c->repo, from, to, &opts);
    if (!rc && git_diff_num_deltas(diff) > (size_t)limit)
        rc = invalid(c->interp, "diff entry limit exceeded");
    if (!rc && patch) {
        Tcl_DStringInit(&out.data);
        rc = git_diff_print(diff, GIT_DIFF_FORMAT_PATCH, patch_line, &out);
        if (out.exceeded) rc = invalid(c->interp, "patch limit exceeded");
        if (!rc) Tcl_SetObjResult(c->interp, text(c, Tcl_DStringValue(&out.data), Tcl_DStringLength(&out.data)));
        Tcl_DStringFree(&out.data);
    } else if (!rc) {
        Tcl_Obj *rows = Tcl_NewListObj(0, NULL);
        for (size_t i = 0; i < git_diff_num_deltas(diff); i++) {
            const git_diff_delta *delta = git_diff_get_delta(diff, i);
            Tcl_Obj *row = Tcl_NewDictObj();
            const char *status = delta->status == GIT_DELTA_ADDED ? "added" :
                                 delta->status == GIT_DELTA_DELETED ? "deleted" : "modified";
            const char *path = delta->status == GIT_DELTA_DELETED ? delta->old_file.path : delta->new_file.path;
            field(row, "status", Tcl_NewStringObj(status, -1));
            field(row, "path", text(c, path, -1));
            Tcl_ListObjAppendElement(NULL, rows, row);
        }
        Tcl_SetObjResult(c->interp, rows);
    }
    git_diff_free(diff);
    git_tree_free(to);
    git_tree_free(from);
    return rc;
}

static int history(Call *c)
{
    git_revwalk *walk = NULL;
    git_oid id;
    int limit;
    if (positive(c, 2, &limit) < 0) return -1;
    int rc = parse_oid(c->interp, &id, c->arg[1]);
    if (!rc) rc = git_revwalk_new(&walk, c->repo);
    if (!rc) rc = git_revwalk_push(walk, &id);
    Tcl_Obj *rows = Tcl_NewListObj(0, NULL);
    Tcl_IncrRefCount(rows);
    while (!rc && limit-- > 0) {
        git_commit *commit = NULL;
        rc = git_revwalk_next(&id, walk);
        if (rc == GIT_ITEROVER) { rc = 0; break; }
        if (!rc) rc = git_commit_lookup(&commit, c->repo, &id);
        if (rc) break;
        Tcl_Obj *row = Tcl_NewDictObj();
        const char *summary = git_commit_summary(commit);
        field(row, "id", hex_id(&id));
        field(row, "time", Tcl_NewWideIntObj(git_commit_time(commit)));
        /* Bound the output even for a commit with a very long subject. */
        int length = 0;
        if (summary) {
            while (length < 1024 && summary[length]) length++;
            while (length && (summary[length] & 0xc0) == 0x80) length--;
        }
        field(row, "summary", text(c, summary ? summary : "", length));
        Tcl_ListObjAppendElement(NULL, rows, row);
        git_commit_free(commit);
    }
    if (!rc) Tcl_SetObjResult(c->interp, rows);
    Tcl_DecrRefCount(rows);
    git_revwalk_free(walk);
    return rc;
}

/* Pack the union of the selected histories. A shallow repository's boundary
 * belongs to the repository, so the receiving side must restore it separately. */
static int pack(Call *c)
{
    git_revwalk *walk = NULL;
    git_packbuilder *builder = NULL;
    Tcl_Obj **tips;
    TgitSize count;
    Output out = {0};
    if (positive(c, 2, &out.limit) < 0 ||
        Tcl_ListObjGetElements(c->interp, c->obj[1], &count, &tips) != TCL_OK) return -1;
    if (!count) return invalid(c->interp, "expected at least one commit ID");
    Tcl_DStringInit(&out.data);
    int rc = git_revwalk_new(&walk, c->repo);
    for (TgitSize i = 0; !rc && i < count; i++) {
        git_oid id;
        rc = parse_oid(c->interp, &id, Tcl_GetString(tips[i]));
        if (!rc) rc = git_revwalk_push(walk, &id);
    }
    if (!rc) rc = git_packbuilder_new(&builder, c->repo);
    if (!rc) rc = git_packbuilder_insert_walk(builder, walk);
    if (!rc) rc = git_packbuilder_foreach(builder, append_bytes, &out);
    if (out.exceeded) rc = invalid(c->interp, "pack limit exceeded");
    if (!rc) Tcl_SetObjResult(c->interp, Tcl_NewByteArrayObj(
        (unsigned char *)Tcl_DStringValue(&out.data), Tcl_DStringLength(&out.data)));
    Tcl_DStringFree(&out.data);
    git_packbuilder_free(builder);
    git_revwalk_free(walk);
    return rc;
}

static int unpack(Call *c)
{
    git_odb *odb = NULL;
    git_odb_writepack *writer = NULL;
    git_indexer_progress stats = {0};
    TgitSize size;
    unsigned char *data = Tcl_GetByteArrayFromObj(c->obj[1], &size);
    if (size < 32 || memcmp(data, "PACK", 4))
        return invalid(c->interp, "expected a Git pack");
    int rc = git_repository_odb(&odb, c->repo);
    if (!rc) rc = git_odb_write_pack(&writer, odb, NULL, NULL);
    if (!rc) rc = writer->append(writer, data, (size_t)size, &stats);
    if (!rc) rc = writer->commit(writer, &stats);
    if (writer) writer->free(writer);
    git_odb_free(odb);
    return rc;
}

const Command tgit_history_commands[] = {
    {"::tgit2::fetch_https", "repository url ref depth maxBytes timeoutSeconds credentialVar", 7, fetch_https, EXTENDED_ERROR},
    {"::tgit2::probe_https", "repository url credentialVar", 3, probe_https, EXTENDED_ERROR},
    {"::tgit2::fetch", "repository url ref depth maxBytes timeoutSeconds", 6, fetch, EXTENDED_ERROR},
    {"::tgit2::resolve", "repository refOrId", 2, resolve, EXTENDED_ERROR},
    {"::tgit2::read_file", "repository commitId path maxBytes", 4, read_file, EXTENDED_ERROR},
    {"::tgit2::read_dir", "repository commitId path recursive maxEntries", 5, read_dir, EXTENDED_ERROR},
    {"::tgit2::diff_tree", "repository fromId toId files|patch maxEntries maxPatchBytes", 6, diff_tree, EXTENDED_ERROR},
    {"::tgit2::log", "repository commitId limit", 3, history, EXTENDED_ERROR},
    {"::tgit2::pack", "repository commitIds maxBytes", 3, pack, EXTENDED_ERROR},
    {"::tgit2::unpack", "repository packBytes", 2, unpack, EXTENDED_ERROR | BINARY_LAST},
    {NULL, NULL, 0, NULL, 0}
};
