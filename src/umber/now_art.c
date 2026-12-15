#include "now_art.h"
#include "ui_internal.h"

#include <umber-shell/media.h>

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

_Static_assert((int)GW_TRACKS == (int)MZT_NOW_ROWS, "Now Playing queue span");

static const char current_key[] = "__current__";

typedef enum image_state {
    IMAGE_EMPTY,
    IMAGE_QUEUED,
    IMAGE_READING,
    IMAGE_READY,
    IMAGE_MISSING,
    IMAGE_FAILED,
} image_state;

typedef struct now_image {
    mzt_art_entry binding;
    uint64_t revision;
    image_state state;
    ush_image pixels;
    bool wanted;
} now_image;

struct mzt_now_art {
    mzt_ui *ui;
    mzt_now_queue queue;
    uint64_t published[GW_TRACKS];
    uint64_t serial, connection, invalidation;

    /* Only the owner retires published buffers. The worker owns a private copy
     * of its path and publishes into a slot only if its revision still matches. */
    pthread_t worker;
    pthread_mutex_t lock;
    pthread_cond_t work;
    bool stopping;
    now_image images[GW_TRACKS];
};

static image_state decode(const char *path, ush_image *image) {
    const ush_image_limits limits = {
        .max_width = 4096,
        .max_height = 4096,
        .max_pixels = 4096U * 4096U,
        .max_file_bytes = 64U * 1024U * 1024U,
    };
    struct stat file;
    if (stat(path, &file) != 0) {
        return errno == ENOENT ? IMAGE_MISSING : IMAGE_FAILED;
    }
    if (!S_ISREG(file.st_mode)) {
        return IMAGE_FAILED;
    }
    errno = 0;
    ush_status result = ush_image_decode_file(path, &limits, image);
    if (result != USH_OK) {
        return result == USH_ERR_IO && errno == ENOENT ? IMAGE_MISSING : IMAGE_FAILED;
    }
    uint32_t side = image->width > image->height ? image->width : image->height;
    if (side <= MZT_NOW_ART_PX) {
        return IMAGE_READY;
    }

    uint32_t w = (image->width * MZT_NOW_ART_PX + side / 2U) / side;
    uint32_t h = (image->height * MZT_NOW_ART_PX + side / 2U) / side;
    if (!w) {
        w = 1;
    }
    if (!h) {
        h = 1;
    }
    unsigned char *scaled = malloc((size_t)w * h * 4U);
    if (!scaled || ush_image_resample_rgba(image->rgba, image->width, image->height, w, h, scaled) != USH_OK) {
        free(scaled);
        return IMAGE_FAILED;
    }
    ush_image_deinit(image);
    *image = (ush_image){.rgba = scaled, .width = w, .height = h};
    return IMAGE_READY;
}

static void *read_images(void *data) {
    mzt_now_art *art = data;
    pthread_mutex_lock(&art->lock);
    while (!art->stopping) {
        now_image *job = NULL;
        for (int i = 0; i < GW_TRACKS; ++i) {
            now_image *p = &art->images[i];
            if (p->state != IMAGE_QUEUED) {
                continue;
            }
            if (!strcmp(p->binding.key, current_key)) {
                job = p;
                break;
            }
            if (!job) {
                job = p;
            }
        }
        if (!job) {
            pthread_cond_wait(&art->work, &art->lock);
            continue;
        }
        job->state = IMAGE_READING;
        uint64_t revision = job->revision;
        char path[sizeof(job->binding.path)];
        memcpy(path, job->binding.path, sizeof(path));
        pthread_mutex_unlock(&art->lock);

        ush_image pixels = {0};
        image_state state = decode(path, &pixels);

        pthread_mutex_lock(&art->lock);
        if (revision == job->revision && !art->stopping) {
            job->state = state;
            if (state == IMAGE_READY) {
                job->pixels = pixels;
                pixels = (ush_image){0};
            }
        }
        ush_image_deinit(&pixels);
    }
    pthread_mutex_unlock(&art->lock);
    return NULL;
}

mzt_now_art *mzt_now_art_create(void) {
    mzt_now_art *art = calloc(1, sizeof(*art));
    if (!art) {
        return NULL;
    }
    if (pthread_mutex_init(&art->lock, NULL)) {
        goto fail;
    }
    if (pthread_cond_init(&art->work, NULL)) {
        goto fail_lock;
    }
    if (pthread_create(&art->worker, NULL, read_images, art)) {
        goto fail_cond;
    }
    return art;

fail_cond:
    pthread_cond_destroy(&art->work);
fail_lock:
    pthread_mutex_destroy(&art->lock);
fail:
    free(art);
    return NULL;
}

static void retire(now_image *image) {
    ush_image_deinit(&image->pixels);
    *image = (now_image){0};
}

void mzt_now_art_set_visible(mzt_now_art *art, mzt_ui *ui, bool visible) {
    if (!art || art->ui == (visible ? ui : NULL)) {
        return;
    }
    if (art->ui) {
        art->ui->now_queue = NULL;
        art->ui->art_sync_dirty = true;
        art->queue = (mzt_now_queue){0};
        memset(art->published, 0, sizeof(art->published));
        pthread_mutex_lock(&art->lock);
        for (int i = 0; i < GW_TRACKS; ++i) {
            retire(&art->images[i]);
        }
        pthread_mutex_unlock(&art->lock);
    }
    art->ui = visible ? ui : NULL;
    if (art->ui) {
        art->ui->now_queue = &art->queue;
        art->ui->art_sync_dirty = true;
    }
}

void mzt_now_art_destroy(mzt_now_art *art) {
    if (!art) {
        return;
    }
    mzt_now_art_set_visible(art, NULL, false);
    pthread_mutex_lock(&art->lock);
    art->stopping = true;
    pthread_cond_signal(&art->work);
    pthread_mutex_unlock(&art->lock);
    pthread_join(art->worker, NULL);
    pthread_cond_destroy(&art->work);
    pthread_mutex_destroy(&art->lock);
    free(art);
}

const mzt_track *mzt_now_art_track(const mzt_now_art *art, const mzt_ipc_state *st, int slot) {
    return art && art->ui ? mzt_now_queue_track(&art->queue, st, slot) : NULL;
}

bool mzt_now_art_can_move(const mzt_now_art *art, const mzt_ui *ui, const mzt_ipc_state *st) {
    return art && ui && art->ui == ui && st && st->conn == MZT_CONN_CONNECTED && !ui->queue_action &&
           !ui->rs_queue_action && !ui->queue_drag && !ui->rs_queue_drag_active &&
           mzt_now_art_track(art, st, 2) != NULL;
}

static const mzt_art_entry *binding_for(const mzt_now_art *art, const mzt_ipc_state *st, const gw_track *track,
                                        int slot) {
    if (!*track->id) {
        return NULL;
    }
    char key[384];
    if (slot) {
        const mzt_track *tr = mzt_now_art_track(art, st, slot);
        if (!tr || strcmp(track->id, tr->occurrence_id)) {
            return NULL;
        }
        mzt_format_track_art_key(tr->artwork_key, tr->ext_id, tr->ext_connection_id, tr->ext_artwork_ref,
                                 tr->ext_artwork_sha256, tr->path, tr->listing_id, tr->recording_id, tr->release_id,
                                 key);
    } else if (strcmp(track->id, st->current_occurrence_id) || st->current_artwork_needs_recheck) {
        return NULL;
    }
    const mzt_art_entry *e = mzt_ipc_artwork_entry(st, slot ? key : current_key);
    if (!e || e->status != MZT_ART_READY || e->needs_recheck || e->path[0] != '/') {
        return NULL;
    }
    if (!slot && ((!st->art_sync_unsupported && e->current_generation != st->current_artwork_generation) ||
                  strcmp(e->path, st->current_artwork_path))) {
        return NULL;
    }
    return e;
}

static bool invalidated(const mzt_now_art *art, const mzt_ipc_state *st, const char *path) {
    if (art->connection != st->connection_generation) {
        return true;
    }
    uint64_t count = st->artwork_invalidation_rev - art->invalidation;
    const size_t cap = sizeof(st->art_inval_ring) / sizeof(st->art_inval_ring[0]);
    if (count > cap) {
        return true;
    }
    for (uint64_t n = 0; n < count; ++n) {
        size_t i = (st->artwork_invalidation_rev - n) % cap;
        if (st->art_inval_is_global[i] || !strcmp(path, st->art_inval_ring[i])) {
            return true;
        }
    }
    return false;
}

static now_image *find_binding(mzt_now_art *art, const mzt_art_entry *e) {
    for (int i = 0; i < GW_TRACKS; ++i) {
        now_image *image = &art->images[i];
        const mzt_art_entry *prev = &image->binding;
        if (image->state && prev->request_generation == e->request_generation && !strcmp(prev->key, e->key) &&
            !strcmp(prev->path, e->path) && !strcmp(prev->content_id, e->content_id) &&
            (strcmp(e->key, current_key) || prev->current_generation == e->current_generation)) {
            return image;
        }
    }
    return NULL;
}

bool mzt_now_art_update(mzt_now_art *art, mzt_ui *ui, mzt_ipc *ipc, gw_frame *frame) {
    if (!frame) {
        return false;
    }
    const mzt_ipc_state *st = mzt_ipc_get_state(ipc);
    bool active = art && ui && art->ui == ui && st && st->conn == MZT_CONN_CONNECTED && st->current_index >= 0 &&
                  mzt_ipc_has_active_track(st);
    const mzt_art_entry *entries[GW_TRACKS] = {0};
    for (int i = 0; i < GW_TRACKS; ++i) {
        gw_track *track = &frame->tracks[i];
        track->rgba = NULL;
        track->width = track->height = 0;
        track->image_revision = 0;
        if (active && i < frame->count) {
            entries[i] = binding_for(art, st, track, i);
        }
    }
    if (!art || !art->ui) {
        return false;
    }

    pthread_mutex_lock(&art->lock);
    for (int i = 0; i < GW_TRACKS; ++i) {
        now_image *image = &art->images[i];
        image->wanted = false;
        if (image->state && (!active || invalidated(art, st, image->binding.path))) {
            retire(image);
        }
    }
    if (active) {
        art->connection = st->connection_generation;
        art->invalidation = st->artwork_invalidation_rev;
    }

    /* Reserve every still-authorized image before reusing slots. A reorder can
     * move a published image to a different card without another decode. */
    for (int i = 0; i < GW_TRACKS; ++i) {
        if (!entries[i]) {
            continue;
        }
        now_image *image = find_binding(art, entries[i]);
        if (!image) {
            continue;
        }
        if (image->state == IMAGE_MISSING) {
            if (mzt_ipc_artwork_handle_enoent(ipc, image->binding.path)) {
                ui->art_sync_dirty = true;
            }
        } else {
            image->wanted = true;
        }
    }
    for (int i = 0; i < GW_TRACKS; ++i) {
        if (art->images[i].state && !art->images[i].wanted) {
            retire(&art->images[i]);
        }
    }

    bool changed = false;
    bool queued = false;
    for (int i = 0; i < GW_TRACKS; ++i) {
        gw_track *track = &frame->tracks[i];
        if (entries[i] && *entries[i]->path) {
            now_image *image = find_binding(art, entries[i]);
            if (!image) {
                for (int j = 0; j < GW_TRACKS; ++j) {
                    if (art->images[j].state) {
                        continue;
                    }
                    art->images[j] = (now_image){
                        .binding = *entries[i],
                        .revision = ++art->serial,
                        .state = IMAGE_QUEUED,
                    };
                    queued = true;
                    break;
                }
            } else if (image->state == IMAGE_READY) {
                track->rgba = image->pixels.rgba;
                track->width = (int)image->pixels.width;
                track->height = (int)image->pixels.height;
                track->image_revision = image->revision;
            }
        }
        if (art->published[i] != track->image_revision) {
            changed = true;
        }
        art->published[i] = track->image_revision;
    }
    if (queued) {
        pthread_cond_signal(&art->work);
    }
    pthread_mutex_unlock(&art->lock);
    return changed;
}
