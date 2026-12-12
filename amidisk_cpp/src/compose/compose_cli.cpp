// `amidisk compose plan|build|ls` (doc/layered-volumes-design.md).

#include "compose/compose_cli.h"

#include "cli_util.h"
#include "compose/compose.h"

#include <iostream>

namespace amidisk::compose {

namespace {

const PartitionSpec* pick(const DiskSpec& d, const std::string& name) {
    if (name.empty()) return &d.partitions[0];
    for (const auto& p : d.partitions) {
        std::string a = p.name, b = name;
        for (auto& c : a) c = char(std::toupper(static_cast<unsigned char>(c)));
        for (auto& c : b) c = char(std::toupper(static_cast<unsigned char>(c)));
        if (a == b) return &p;
    }
    throw ComposeError("no partition " + name);
}

void print_tree(const Node& n, const std::string& at, const PartitionSpec& p) {
    for (const Node* c : ordered_children(n)) {
        const std::string path = at.empty() ? c->name : at + "/" + c->name;
        const std::string layer = c->layer >= 0 ? p.layers[size_t(c->layer)].name : "";
        if (c->is_dir) {
            std::cout << "      <dir>  " << amiga_to_utf8(path) << "/  [" << layer << "]\n";
            print_tree(*c, path, p);
        } else {
            std::cout << std::string(11 > std::to_string(c->size).size()
                                         ? 11 - std::to_string(c->size).size() : 0, ' ')
                      << c->size << "  " << amiga_to_utf8(path) << "  [" << layer << "]\n";
        }
    }
}

}  // namespace

int cmd_compose_plan(const std::string& descriptor) {
    const DiskSpec d = load_descriptor(descriptor);
    for (const auto& p : d.partitions) {
        UnionReport r;
        build_union(p, NameRules::for_dos_type(p.dos_type), r);
        std::cout << p.name << ": " << r.files << " files, " << r.dirs << " folders, "
                  << human_size(r.bytes) << " from " << p.layers.size() << " layer(s)\n";
        for (const auto& l : r.lines) std::cout << "  " << l << "\n";
    }
    return 0;
}

int cmd_compose_ls(const std::string& descriptor, const std::string& partition) {
    const DiskSpec d = load_descriptor(descriptor);
    const PartitionSpec* p = pick(d, partition);
    UnionReport r;
    auto root = build_union(*p, NameRules::for_dos_type(p->dos_type), r);
    print_tree(*root, "", *p);
    return 0;
}

int cmd_compose_build(const std::string& descriptor, const std::string& out, bool force,
                      bool check) {
    const DiskSpec d = load_descriptor(descriptor);
    BuildOptions o;
    o.force = force;
    o.check = check;
    o.log = [](const std::string& s) { std::cout << s << "\n"; };
    const BuildResult r = build_image(d, out, o);
    std::cout << "built " << out << " (" << human_size(r.image_size) << ")\n";
    return 0;
}

int cmd_compose_image(const std::string& descriptor, const std::string& cache_dir, bool quiet) {
    const DiskSpec d = load_descriptor(descriptor);
    BuildOptions o;
    if (!quiet) o.log = [](const std::string& s) { std::cerr << s << "\n"; };
    bool built = false;
    const std::string path = build_cached(d, cache_dir, o, &built);
    if (!quiet) std::cerr << (built ? "built " : "cached ") << content_key(d) << "\n";
    std::cout << path << "\n";         // stdout: the path only, for scripts
    return 0;
}

int cmd_compose_session(const std::string& descriptor) {
    const DiskSpec d = load_descriptor(descriptor);
    switch (d.writes.session) {
    case DiskSpec::Session::Discard:
        std::cout << "discard\n";
        break;
    case DiskSpec::Session::Delta:
        std::cout << "delta " << (d.writes.delta.empty() ? d.descriptor_path + ".delta" : d.writes.delta) << "\n";
        break;
    case DiskSpec::Session::Flat:
        std::cout << "flat " << (d.writes.flat.empty() ? d.descriptor_path + ".flat.hdf" : d.writes.flat) << "\n";
        break;
    }
    return 0;
}

int cmd_compose_flatten(const std::string& descriptor, const std::string& out,
                        const std::string& delta, const std::string& cache_dir) {
    DiskSpec d = load_descriptor(descriptor);
    if (!delta.empty()) {
        d.writes.session = DiskSpec::Session::Delta;
        d.writes.delta = delta;
    }
    ComposedSession s(d, cache_dir);
    s.flatten(out);
    std::cout << "flattened " << out << " (" << s.restored_blocks() << " sectors from the delta)\n";
    return 0;
}

}  // namespace amidisk::compose
