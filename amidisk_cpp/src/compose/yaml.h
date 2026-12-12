// YAML descriptors (*.amicompose.yaml): a strict subset of YAML 1.2 read into
// the same JSON value a *.amicompose.json holds.
//
// The subset is the part a descriptor needs: block mappings and sequences
// (compact "- key: value" items, sequences at the key's indentation), flow
// collections ([a, b], {k: v}; they may span lines), plain, single- and
// double-quoted scalars, comments, one document with optional "---"/"...".
// Scalars resolve by the YAML 1.2 core schema (null, true/false, integers in
// decimal/0o/0x, floats).
//
// Whatever this reader accepts, a YAML 1.2 parser reads as the same value.
// What it does not support is an error, never a different reading: anchors,
// aliases, tags, directives, block scalars (| >), complex keys (?), multi-line
// plain or quoted scalars, several documents, tabs in indentation, duplicate
// keys.  Plain scalars that YAML 1.1 parsers read differently (yes/no/on/off,
// y/n, 0755-style octals, 1_000) are refused too: quote them.
#pragma once

#include <nlohmann/json.hpp>

#include <string>

namespace amidisk::compose {

// Throws ComposeError("yaml:LINE:COL: ...") on anything outside the subset.
nlohmann::json parse_yaml(const std::string& text);

}  // namespace amidisk::compose
