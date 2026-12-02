/* Undo / redo for the canvas (Ctrl+Z, Ctrl+Shift+Z / Ctrl+Y): snapshots of the nodes (file, position, playback
 * settings) and the wires, taken before each action. Restoring never deletes or rewrites files: an undone edit just
 * points the node back at its previous file, an undone output node is only taken off the canvas. */
#include "app.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { int id; char *path; float x, y; bool is_output; int loop; float speed; } SNode;
typedef struct { char label[48]; SNode *n; int nn; Wire *w; int nw; } Snap;

constexpr int UNDO_MAX = 64;
static Snap undo_st[UNDO_MAX], redo_st[UNDO_MAX];
static int nundo, nredo;

static void snap_free(Snap *s)
{
    for (int i = 0; i < s->nn; i++) free(s->n[i].path);
    free(s->n); free(s->w);
    *s = (Snap){ 0 };
}

static Snap snap_take(const char *label)
{
    Snap s = { 0 };
    str_copy(s.label, sizeof s.label, label ? label : "");
    s.n = calloc((size_t)nodes.count + 1, sizeof *s.n);
    for (int i = 0; i < nodes.count; i++) {
        const Node *n = &nodes.items[i];
        s.n[s.nn++] = (SNode){ n->id, strdup(n->path), n->x, n->y, n->is_output, n->loop, n->speed };
    }
    s.w = malloc(sizeof(Wire) * ((size_t)nwires + 1));
    if (nwires) memcpy(s.w, wires, sizeof(Wire) * (size_t)nwires);
    s.nw = nwires;
    return s;
}

static bool snap_same(const Snap *a, const Snap *b)
{
    if (a->nn != b->nn || a->nw != b->nw) return false;
    for (int i = 0; i < a->nn; i++) {
        const SNode *p = &a->n[i], *q = &b->n[i];
        if (p->id != q->id || p->x != q->x || p->y != q->y || p->loop != q->loop || p->speed != q->speed || strcmp(p->path, q->path)) return false;
    }
    return !a->nw || !memcmp(a->w, b->w, sizeof(Wire) * (size_t)a->nw);
}

static void stack_push(Snap *st, int *n, Snap s)
{
    if (*n == UNDO_MAX) { snap_free(&st[0]); memmove(&st[0], &st[1], sizeof(Snap) * (UNDO_MAX - 1)); (*n)--; }
    st[(*n)++] = s;
}

void undo_push(const char *label)
{
    Snap s = snap_take(label);
    if (nundo && snap_same(&undo_st[nundo - 1], &s)) { snap_free(&s); return; }
    stack_push(undo_st, &nundo, s);
    while (nredo) snap_free(&redo_st[--nredo]);
}

void undo_clear(void)
{
    while (nundo) snap_free(&undo_st[--nundo]);
    while (nredo) snap_free(&redo_st[--nredo]);
}

static void snap_apply(const Snap *s)
{
    for (int i = nodes.count - 1; i >= 0; i--) {   /* nodes added after the snapshot leave the canvas (their files stay) */
        bool keep = false;
        for (int k = 0; k < s->nn && !keep; k++) keep = s->n[k].id == nodes.items[i].id;
        if (!keep) node_remove(nodes.items[i].id);
    }
    for (int k = 0; k < s->nn; k++) {
        const SNode *p = &s->n[k];
        Node *n = node_by_id(p->id);
        if (!n) {
            if (media_add_as(p->path, p->x, p->y, p->is_output, p->id) < 0) continue;
            n = node_by_id(p->id);
        } else if (strcmp(n->path, p->path)) {
            if (audio_playing(n)) audio_stop();
            str_copy(n->path, sizeof n->path, p->path);
            str_copy(n->name, sizeof n->name, path_base(p->path));
            media_reload(n);
        }
        n->x = p->x; n->y = p->y; n->is_output = p->is_output; n->loop = p->loop; n->speed = p->speed;
    }
    wires_set(s->w, s->nw);
}

static bool step(Snap *from, int *nfrom, Snap *to, int *nto, const char *verb)
{
    if (!*nfrom) { app_notice(false, "Nothing to %s.", verb); return false; }
    Snap s = from[--(*nfrom)];
    stack_push(to, nto, snap_take(s.label));
    snap_apply(&s);
    app_notice(false, "%s: %s", !strcmp(verb, "undo") ? "Undone" : "Redone", s.label[0] ? s.label : "change");
    snap_free(&s);
    return true;
}

bool undo(void) { return step(undo_st, &nundo, redo_st, &nredo, "undo"); }
bool redo(void) { return step(redo_st, &nredo, undo_st, &nundo, "redo"); }
int  undo_depth(void) { return nundo; }
