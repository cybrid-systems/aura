/* aura-git native backend (#5709): the in-process libgit2 half of the
 * git-* surface, as an aura_ext ABI 1 library.
 *
 * aura builds this file as build/ext/libaura_git.so (AURA_ENABLE_GIT=ON and
 * libgit2 found) and loads it through (git-native name). Policy stays in
 * aura: (git-jail op ...) runs the effect choke, the tenant exec fence, the
 * tenant string and path checks, and the jailed git child. This library is
 * only reached on its 'passthrough answer (Soft/Off, no jail armed).
 *
 * Every call opens the repository that contains the current directory and
 * frees it before returning, so calls on different threads do not share
 * libgit2 state. Output formats match the git CLI faces the prims replace.
 */
#define _POSIX_C_SOURCE 200809L

#include "aura_ext.h"

#include <git2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const uint32_t aura_ext_abi = AURA_EXT_ABI;
const uint32_t aura_ext_value_abi = AURA_VALUE_ABI;

static const aura_host_api* g_host;

typedef struct Buf {
    char* data;
    size_t len;
    size_t cap;
    int failed;
} Buf;

static void buf_append(Buf* buf, const char* data, size_t len) {
    if (buf->failed || len == 0)
        return;
    if (buf->len + len + 1 > buf->cap) {
        size_t cap = buf->cap != 0 ? buf->cap : 256;
        char* grown;
        while (cap < buf->len + len + 1)
            cap *= 2;
        grown = (char*)realloc(buf->data, cap);
        if (grown == 0) {
            buf->failed = 1;
            return;
        }
        buf->data = grown;
        buf->cap = cap;
    }
    memcpy(buf->data + buf->len, data, len);
    buf->len += len;
    buf->data[buf->len] = '\0';
}

static void buf_puts(Buf* buf, const char* text) {
    buf_append(buf, text, strlen(text));
}

static void buf_chop_newline(Buf* buf) {
    if (buf->len > 0 && buf->data[buf->len - 1] == '\n')
        buf->data[--buf->len] = '\0';
}

/* Hands the text to aura and frees the buffer. */
static aura_v buf_finish(Buf* buf) {
    aura_v out;
    if (buf->failed) {
        free(buf->data);
        return g_host->make_error("aura-git: out of memory");
    }
    out = g_host->make_string(buf->data != 0 ? buf->data : "", buf->len);
    free(buf->data);
    return out;
}

static git_repository* open_repo(void) {
    git_repository* repo = 0;
    if (git_repository_open_ext(&repo, ".", 0, 0) != 0)
        return 0;
    return repo;
}

static char index_code(unsigned status) {
    if (status & GIT_STATUS_INDEX_NEW)
        return 'A';
    if (status & GIT_STATUS_INDEX_MODIFIED)
        return 'M';
    if (status & GIT_STATUS_INDEX_DELETED)
        return 'D';
    if (status & GIT_STATUS_INDEX_RENAMED)
        return 'R';
    if (status & GIT_STATUS_INDEX_TYPECHANGE)
        return 'T';
    return '?';
}

static char worktree_code(unsigned status) {
    if (status & GIT_STATUS_WT_NEW)
        return '?';
    if (status & GIT_STATUS_WT_MODIFIED)
        return 'M';
    if (status & GIT_STATUS_WT_DELETED)
        return 'D';
    if (status & GIT_STATUS_WT_RENAMED)
        return 'R';
    if (status & GIT_STATUS_WT_TYPECHANGE)
        return 'T';
    if (status & GIT_STATUS_WT_UNREADABLE)
        return '!';
    return '?';
}

/* (status) → "XY path" lines, the git status --short shape aura used. */
static aura_v git_ext_status(const aura_v* args, size_t nargs) {
    git_repository* repo = open_repo();
    git_status_list* list = 0;
    Buf buf = {0, 0, 0, 0};
    size_t index;
    size_t count;
    (void)args;
    (void)nargs;
    if (repo == 0)
        return buf_finish(&buf);
    if (git_status_list_new(&list, repo, 0) == 0) {
        count = git_status_list_entrycount(list);
        for (index = 0; index < count; ++index) {
            const git_status_entry* entry = git_status_byindex(list, index);
            const char* path = "?";
            char head[8];
            if (entry == 0 || entry->status == GIT_STATUS_CURRENT)
                continue;
            if (entry->head_to_index != 0 && entry->head_to_index->old_file.path != 0)
                path = entry->head_to_index->old_file.path;
            else if (entry->index_to_workdir != 0 && entry->index_to_workdir->old_file.path != 0)
                path = entry->index_to_workdir->old_file.path;
            /* Same columns as the old host prim: "%c%c %c%c %s". */
            snprintf(head, sizeof head, "%c  %c  ", index_code(entry->status),
                     worktree_code(entry->status));
            buf_puts(&buf, head);
            buf_puts(&buf, path);
            buf_puts(&buf, "\n");
        }
        git_status_list_free(list);
    }
    git_repository_free(repo);
    buf_chop_newline(&buf);
    return buf_finish(&buf);
}

static int head_tree(git_repository* repo, git_tree** out) {
    git_object* object = 0;
    int rc;
    *out = 0;
    if (git_revparse_single(&object, repo, "HEAD^{tree}") != 0)
        return -1;
    rc = git_tree_lookup(out, repo, git_object_id(object));
    git_object_free(object);
    return rc;
}

/* (diff staged) → unified diff: index vs HEAD when staged is 1, else
 * worktree vs index. */
static aura_v git_ext_diff(const aura_v* args, size_t nargs) {
    git_repository* repo;
    git_diff* diff = 0;
    git_diff_options opts;
    Buf buf = {0, 0, 0, 0};
    int64_t staged = 0;
    size_t index;
    if (nargs != 1 || g_host->as_int(args[0], &staged) != 0)
        return g_host->make_error("aura-git: diff expected (Int)");
    if (git_diff_options_init(&opts, GIT_DIFF_OPTIONS_VERSION) != 0)
        return g_host->make_error("aura-git: diff options");
    repo = open_repo();
    if (repo == 0)
        return buf_finish(&buf);
    opts.context_lines = 3;
    opts.interhunk_lines = 0;
    if (staged != 0) {
        git_tree* tree = 0;
        git_index* idx = 0;
        (void)head_tree(repo, &tree);
        if (git_repository_index(&idx, repo) == 0) {
            (void)git_diff_tree_to_index(&diff, repo, tree, idx, &opts);
            git_index_free(idx);
        }
        git_tree_free(tree);
    } else {
        (void)git_diff_index_to_workdir(&diff, repo, 0, &opts);
    }
    if (diff != 0) {
        const size_t count = git_diff_num_deltas(diff);
        for (index = 0; index < count; ++index) {
            git_patch* patch = 0;
            git_buf text;
            memset(&text, 0, sizeof text);
            if (git_patch_from_diff(&patch, diff, index) != 0 || patch == 0)
                continue;
            if (git_patch_to_buf(&text, patch) == 0 && text.ptr != 0)
                buf_append(&buf, text.ptr, text.size);
            git_buf_dispose(&text);
            git_patch_free(patch);
        }
        git_diff_free(diff);
    }
    git_repository_free(repo);
    return buf_finish(&buf);
}

/* (log n) → "<sha> <subject>" lines, newest first, n in [1, 1000]. */
static aura_v git_ext_log(const aura_v* args, size_t nargs) {
    git_repository* repo;
    git_revwalk* walker = 0;
    git_oid oid;
    Buf buf = {0, 0, 0, 0};
    int64_t n = 10;
    int64_t seen = 0;
    if (nargs != 1 || g_host->as_int(args[0], &n) != 0)
        return g_host->make_error("aura-git: log expected (Int)");
    if (n < 1)
        n = 1;
    if (n > 1000)
        n = 1000;
    repo = open_repo();
    if (repo == 0)
        return buf_finish(&buf);
    if (git_revwalk_new(&walker, repo) == 0) {
        git_revwalk_sorting(walker, GIT_SORT_TIME);
        if (git_revwalk_push_head(walker) == 0) {
            while (seen < n && git_revwalk_next(&oid, walker) == 0) {
                git_commit* commit = 0;
                ++seen;
                if (git_commit_lookup(&commit, repo, &oid) == 0) {
                    const char* message = git_commit_message(commit);
                    const char* end;
                    char sha[GIT_OID_MAX_HEXSIZE + 1];
                    git_oid_tostr(sha, 8, &oid);
                    buf_puts(&buf, sha);
                    buf_puts(&buf, " ");
                    if (message == 0)
                        message = "";
                    end = strchr(message, '\n');
                    buf_append(&buf, message, end != 0 ? (size_t)(end - message) : strlen(message));
                    buf_puts(&buf, "\n");
                    git_commit_free(commit);
                }
            }
        }
        git_revwalk_free(walker);
    }
    git_repository_free(repo);
    buf_chop_newline(&buf);
    return buf_finish(&buf);
}

/* (branch_current) → branch name, "" when detached or not a repo. */
static aura_v git_ext_branch_current(const aura_v* args, size_t nargs) {
    git_repository* repo = open_repo();
    git_reference* head = 0;
    Buf buf = {0, 0, 0, 0};
    (void)args;
    (void)nargs;
    if (repo == 0)
        return buf_finish(&buf);
    if (git_repository_head(&head, repo) == 0) {
        const char* name = git_reference_shorthand(head);
        if (name != 0)
            buf_puts(&buf, name);
        git_reference_free(head);
    }
    git_repository_free(repo);
    return buf_finish(&buf);
}

/* (rev_parse) → short HEAD sha (7 hex digits). */
static aura_v git_ext_rev_parse(const aura_v* args, size_t nargs) {
    git_repository* repo = open_repo();
    git_object* object = 0;
    Buf buf = {0, 0, 0, 0};
    (void)args;
    (void)nargs;
    if (repo == 0)
        return buf_finish(&buf);
    if (git_revparse_single(&object, repo, "HEAD") == 0) {
        /* Unique abbreviation (core.abbrev, at least 7), like --short. */
        git_buf sha;
        memset(&sha, 0, sizeof sha);
        if (git_object_short_id(&sha, object) == 0 && sha.ptr != 0)
            buf_append(&buf, sha.ptr, sha.size);
        git_buf_dispose(&sha);
        git_object_free(object);
    }
    git_repository_free(repo);
    return buf_finish(&buf);
}

/* (commit message) → 0, or -1 on any failure. Commits the index on HEAD. */
static aura_v git_ext_commit(const aura_v* args, size_t nargs) {
    git_repository* repo;
    git_index* idx = 0;
    git_tree* tree = 0;
    git_object* parent_obj = 0;
    git_commit* parent = 0;
    git_signature* sig = 0;
    git_oid tree_oid;
    git_oid commit_oid;
    const char* data = 0;
    size_t len = 0;
    char* message;
    int rc = -1;
    if (nargs != 1 || g_host->string_data(args[0], &data, &len) != 0 || data == 0)
        return g_host->make_int(-1);
    message = (char*)malloc(len + 1);
    if (message == 0)
        return g_host->make_int(-1);
    memcpy(message, data, len);
    message[len] = '\0';
    repo = open_repo();
    if (repo != 0 && git_repository_index(&idx, repo) == 0 &&
        git_index_write_tree(&tree_oid, idx) == 0 && git_tree_lookup(&tree, repo, &tree_oid) == 0 &&
        git_signature_default(&sig, repo) == 0) {
        const git_commit* parents[1];
        if (git_revparse_single(&parent_obj, repo, "HEAD^{commit}") == 0)
            (void)git_commit_lookup(&parent, repo, git_object_id(parent_obj));
        parents[0] = parent;
        if (git_commit_create(&commit_oid, repo, "HEAD", sig, sig, "UTF-8", message, tree,
                              parent != 0 ? 1 : 0, parents) == 0)
            rc = 0;
    }
    git_signature_free(sig);
    git_commit_free(parent);
    git_object_free(parent_obj);
    git_tree_free(tree);
    git_index_free(idx);
    git_repository_free(repo);
    free(message);
    return g_host->make_int(rc);
}

/* (stage path) → 0, or -1. aura-git/git calls it once per path. */
static aura_v git_ext_stage(const aura_v* args, size_t nargs) {
    git_repository* repo;
    git_index* idx = 0;
    git_strarray paths;
    const char* data = 0;
    size_t len = 0;
    char* path;
    int rc = -1;
    if (nargs != 1 || g_host->string_data(args[0], &data, &len) != 0 || data == 0 || len == 0)
        return g_host->make_int(-1);
    path = (char*)malloc(len + 1);
    if (path == 0)
        return g_host->make_int(-1);
    memcpy(path, data, len);
    path[len] = '\0';
    paths.strings = &path;
    paths.count = 1;
    repo = open_repo();
    if (repo != 0 && git_repository_index(&idx, repo) == 0 &&
        git_index_add_all(idx, &paths, 0, 0, 0) == 0 && git_index_write(idx) == 0)
        rc = 0;
    git_index_free(idx);
    git_repository_free(repo);
    free(path);
    return g_host->make_int(rc);
}

static void publish(void (*reg)(const aura_prim_desc*), const char* name, const char* sig,
                    uint32_t effects, uint32_t flags, aura_v (*fn)(const aura_v*, size_t)) {
    aura_prim_desc desc;
    desc.name = name;
    desc.sig = sig;
    desc.effects = effects;
    desc.flags = flags;
    desc.fn = fn;
    reg(&desc);
}

int aura_ext_init(const aura_host_api* host, void (*reg)(const aura_prim_desc*)) {
    const uint32_t read = AURA_EXT_EFFECT_IO_READ;
    const uint32_t write = AURA_EXT_EFFECT_IO_READ | AURA_EXT_EFFECT_IO_WRITE;
    if (host == 0 || reg == 0 || host->make_string == 0 || host->make_int == 0 ||
        host->string_data == 0 || host->as_int == 0 || host->make_error == 0)
        return 1;
    if (git_libgit2_init() < 0)
        return 2;
    g_host = host;
    publish(reg, "status", "() -> String", read, AURA_EXT_BLOCKING, git_ext_status);
    publish(reg, "diff", "(Int) -> String", read, AURA_EXT_BLOCKING, git_ext_diff);
    publish(reg, "log", "(Int) -> String", read, AURA_EXT_BLOCKING, git_ext_log);
    publish(reg, "branch_current", "() -> String", read, 0, git_ext_branch_current);
    publish(reg, "rev_parse", "() -> String", read, 0, git_ext_rev_parse);
    publish(reg, "commit", "(String) -> Int", write, AURA_EXT_BLOCKING, git_ext_commit);
    publish(reg, "stage", "(String) -> Int", write, AURA_EXT_BLOCKING, git_ext_stage);
    return 0;
}
