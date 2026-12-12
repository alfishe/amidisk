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

/* The cached base image of a descriptor (*.amicompose.json), built when its
 * inputs changed.  cache_dir NULL or "" = <descriptor folder>/.amicompose-cache.
 * Writes the image path to path_out; 0 on success, -1 on error. */
int amicompose_image(const char* descriptor, const char* cache_dir, char* path_out,
                     size_t path_len, char* err, size_t errlen);

/* A composed disk at run time: the base image read-only, the writes in a
 * session layer that is dropped at close (phase C3: no delta/write-back yet). */
typedef struct amicompose_disk amicompose_disk;

amicompose_disk* amicompose_open(const char* descriptor, const char* cache_dir, char* err,
                                 size_t errlen);
uint64_t amicompose_size(const amicompose_disk* disk);
/* offset and len in whole 512-byte sectors; 0 on success, -1 on error */
int amicompose_read(amicompose_disk* disk, uint64_t offset, void* buf, size_t len);
int amicompose_write(amicompose_disk* disk, uint64_t offset, const void* buf, size_t len);
int amicompose_flush(amicompose_disk* disk);
void amicompose_close(amicompose_disk* disk);
/* the last error of read/write/flush on this disk ("" when none) */
const char* amicompose_last_error(const amicompose_disk* disk);

#ifdef __cplusplus
}
#endif

#endif
