#include "compose/amicompose.h"

#include "blkdev/blkdev.h"
#include "compose/compose.h"

#include <cstring>
#include <memory>
#include <string>

using namespace amidisk;

struct amicompose_disk {
    std::unique_ptr<compose::ComposedSession> session;
    std::shared_ptr<BlockDevice> dev;
    std::string error;
};

namespace {

void set_err(char* err, size_t errlen, const std::string& msg) {
    if (!err || !errlen) return;
    std::strncpy(err, msg.c_str(), errlen - 1);
    err[errlen - 1] = '\0';
}

bool aligned(uint64_t off, size_t len) { return off % 512 == 0 && len % 512 == 0; }

}  // namespace

extern "C" {

int amicompose_image(const char* descriptor, const char* cache_dir, char* path_out,
                     size_t path_len, char* err, size_t errlen) {
    try {
        const auto spec = compose::load_descriptor(descriptor ? descriptor : "");
        const std::string p = compose::build_cached(spec, cache_dir ? cache_dir : "");
        if (!path_out || p.size() + 1 > path_len) throw compose::ComposeError("path buffer too small");
        std::memcpy(path_out, p.c_str(), p.size() + 1);
        return 0;
    } catch (const std::exception& e) {
        set_err(err, errlen, e.what());
        return -1;
    }
}

amicompose_disk* amicompose_open(const char* descriptor, const char* cache_dir, char* err,
                                 size_t errlen) {
    try {
        const auto spec = compose::load_descriptor(descriptor ? descriptor : "");
        auto d = std::make_unique<amicompose_disk>();
        d->session = std::make_unique<compose::ComposedSession>(spec, cache_dir ? cache_dir : "");
        d->dev = d->session->device();
        return d.release();
    } catch (const std::exception& e) {
        set_err(err, errlen, e.what());
        return nullptr;
    }
}

uint64_t amicompose_size(const amicompose_disk* d) { return d ? d->dev->size_bytes() : 0; }

int amicompose_read(amicompose_disk* d, uint64_t off, void* buf, size_t len) {
    if (!d) return -1;
    try {
        if (!aligned(off, len)) throw compose::ComposeError("unaligned read");
        d->dev->read(off, std::span<uint8_t>(static_cast<uint8_t*>(buf), len));
        return 0;
    } catch (const std::exception& e) {
        d->error = e.what();
        return -1;
    }
}

int amicompose_write(amicompose_disk* d, uint64_t off, const void* buf, size_t len) {
    if (!d) return -1;
    try {
        if (!aligned(off, len)) throw compose::ComposeError("unaligned write");
        d->dev->write(off, std::span<const uint8_t>(static_cast<const uint8_t*>(buf), len));
        return 0;
    } catch (const std::exception& e) {
        d->error = e.what();
        return -1;
    }
}

int amicompose_flush(amicompose_disk* d) {
    if (!d) return -1;
    try {
        d->dev->flush();
        return 0;
    } catch (const std::exception& e) {
        d->error = e.what();
        return -1;
    }
}

int amicompose_finish(amicompose_disk* d, char* path_out, size_t path_len) {
    if (!d) return -1;
    try {
        const std::string p = d->session->finish();
        if (path_out && path_len) {
            std::strncpy(path_out, p.c_str(), path_len - 1);
            path_out[path_len - 1] = '\0';
        }
        return 0;
    } catch (const std::exception& e) {
        d->error = e.what();
        return -1;
    }
}

int amicompose_save(amicompose_disk* d, const char* kind, const char* path) {
    if (!d) return -1;
    try {
        const std::string k = kind ? kind : "", p = path ? path : "";
        if (p.empty()) throw compose::ComposeError("no path");
        if (k == "delta") d->session->save_delta(p);
        else if (k == "flat") d->session->flatten(p);
        else throw compose::ComposeError("kind: delta or flat");
        return 0;
    } catch (const std::exception& e) {
        d->error = e.what();
        return -1;
    }
}

void amicompose_close(amicompose_disk* d) { delete d; }

const char* amicompose_last_error(const amicompose_disk* d) { return d ? d->error.c_str() : ""; }

}  // extern "C"
