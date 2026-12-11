#define _POSIX_C_SOURCE 200809L

#include "session.h"

#include <stdlib.h>

/* --- lifecycle --- */

int session_table_init(session_table_t *t, uint32_t cap, uint32_t max_rooms) {
    if (t == NULL || cap == 0 || max_rooms == 0) {
        return SESS_ERR_ARG;
    }

    /* One allocation: cap session_t headers followed by cap room lists.
     * slots[i].rooms points into the i-th room block. */
    uint8_t *block = calloc(cap, sizeof(session_t) + max_rooms * sizeof(uint32_t));
    if (block == NULL) {
        return SESS_ERR_ARG; /* allocation failure surfaces as ARG for now */
    }

    t->slots = (session_t *)block;
    t->cap = cap;
    t->max_rooms = max_rooms;
    t->count = 0;
    uint8_t *room_area = block + sizeof(session_t) * cap;
    for (uint32_t i = 0; i < cap; i++) {
        t->slots[i].fd = -1;
        t->slots[i].rooms_cap = max_rooms;
        t->slots[i].rooms = (uint32_t *)(room_area + i * max_rooms * sizeof(uint32_t));
    }
    return SESS_OK;
}

void session_table_destroy(session_table_t *t) {
    if (t == NULL || t->slots == NULL) {
        return;
    }
    free(t->slots); /* single block: one free */
    t->slots = NULL;
    t->cap = t->max_rooms = t->count = 0;
}

/* --- add / find --- */

int session_add(session_table_t *t, int fd, uint64_t now_ms) {
    if (t == NULL || t->slots == NULL || fd < 0) {
        return SESS_ERR_ARG;
    }
    if (t->count >= t->cap) {
        return SESS_ERR_FULL;
    }

    for (uint32_t i = 0; i < t->cap; i++) {
        if (t->slots[i].fd != -1) {
            continue; /* occupied */
        }
        session_t *s = &t->slots[i];
        s->fd = fd;
        s->user_id = 0;
        s->last_recv_ms = now_ms;
        s->next_ping_at = now_ms;
        s->pending_ping = 0;
        s->room_count = 0;
        t->count++;
        return (int)i;
    }
    return SESS_ERR_FULL; /* unreachable: count < cap implies a free slot */
}

int session_find_fd(const session_table_t *t, int fd) {
    if (t == NULL || t->slots == NULL || fd < 0) {
        return SESS_ERR_ARG;
    }
    for (uint32_t i = 0; i < t->cap; i++) {
        if (t->slots[i].fd == fd) {
            return (int)i;
        }
    }
    return SESS_ERR_NOT_FOUND;
}

session_t *session_get(const session_table_t *t, uint32_t index) {
    if (t == NULL || t->slots == NULL || index >= t->cap) {
        return NULL;
    }
    return &t->slots[index];
}

/* --- remove --- */

int session_remove_fd(session_table_t *t, int fd) {
    if (t == NULL || t->slots == NULL || fd < 0) {
        return SESS_ERR_ARG;
    }
    for (uint32_t i = 0; i < t->cap; i++) {
        if (t->slots[i].fd == fd) {
            session_t *s = &t->slots[i];
            s->fd = -1;
            s->user_id = 0;
            s->room_count = 0;
            s->pending_ping = 0;
            t->count--;
            return SESS_OK;
        }
    }
    return SESS_ERR_NOT_FOUND;
}

/* --- state updates --- */

void session_touch(session_t *s, uint64_t now_ms) {
    if (s == NULL) {
        return;
    }
    s->last_recv_ms = now_ms;
    s->pending_ping = 0;
}

void session_set_user(session_t *s, uint32_t user_id) {
    if (s == NULL) {
        return;
    }
    s->user_id = user_id;
}

int session_join_room(session_t *s, uint32_t room_id) {
    if (s == NULL) {
        return SESS_ERR_ARG;
    }
    for (uint32_t i = 0; i < s->room_count; i++) {
        if (s->rooms[i] == room_id) {
            return SESS_OK; /* already a member: idempotent */
        }
    }
    if (s->room_count >= s->rooms_cap) {
        return SESS_ERR_FULL;
    }
    s->rooms[s->room_count++] = room_id;
    return SESS_OK;
}

int session_leave_room(session_t *s, uint32_t room_id) {
    if (s == NULL) {
        return SESS_ERR_ARG;
    }
    for (uint32_t i = 0; i < s->room_count; i++) {
        if (s->rooms[i] == room_id) {
            /* compact in place: order of remaining rooms is irrelevant */
            s->rooms[i] = s->rooms[s->room_count - 1];
            s->room_count--;
            return SESS_OK;
        }
    }
    return SESS_ERR_NOT_FOUND;
}