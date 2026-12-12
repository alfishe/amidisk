/*
 * amicompose — Amiga disks composed from layers of host folders, images and
 * archives (amidisk doc/layered-volumes-design.md).  A C interface for
 * emulators (x5000-emu's QEMU, quaesar-ng).
 *
 * Errors: functions that can fail take (err, errlen) and write a message
 * there; NULL/-1 is returned.
 */
#ifndef AMICOMPOSE_H
#define AMICOMPOSE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The cached base image of a descriptor (*.amicompose.json, or .yaml/.yml), built when its
 * inputs changed.  cache_dir NULL or "" = <descriptor folder>/.amicompose-cache.
 * Writes the image path to path_out; 0 on success, -1 on error. */
int amicompose_image(const char* descriptor, const char* cache_dir, char* path_out,
                     size_t path_len, char* err, size_t errlen);

/* A composed disk at run time: the base image read-only, the writes in a
 * session layer.  With "writes": {"session": "delta"} in the descriptor an
 * earlier delta is loaded at open (only onto the base it was made for). */
typedef struct amicompose_disk amicompose_disk;

amicompose_disk* amicompose_open(const char* descriptor, const char* cache_dir, char* err,
                                 size_t errlen);
uint64_t amicompose_size(const amicompose_disk* disk);
/* offset and len in whole 512-byte sectors; 0 on success, -1 on error */
int amicompose_read(amicompose_disk* disk, uint64_t offset, void* buf, size_t len);
int amicompose_write(amicompose_disk* disk, uint64_t offset, const void* buf, size_t len);
int amicompose_flush(amicompose_disk* disk);
/* Apply the descriptor's writes.session: "discard" (nothing), "delta" (the
 * session's sectors to the delta file), "flat" (base + session to a new
 * image).  Writes the file's path to path_out (may be NULL); 0 / -1. */
int amicompose_finish(amicompose_disk* disk, char* path_out, size_t path_len);
/* Save explicitly: kind "delta" or "flat", to `path`; 0 / -1. */
int amicompose_save(amicompose_disk* disk, const char* kind, const char* path);
/* Close; unsaved session writes are dropped. */
void amicompose_close(amicompose_disk* disk);
/* the last error of read/write/flush on this disk ("" when none) */
const char* amicompose_last_error(const amicompose_disk* disk);

#ifdef __cplusplus
}
#endif

#endif
