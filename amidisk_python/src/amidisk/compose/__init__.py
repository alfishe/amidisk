"""Layered volumes: Amiga disks composed from host folders, images and
archives (doc/layered-volumes-design.md).

The counterpart of the C++ module: the same descriptors, content keys, cache
folders, delta files and sidecars, so both tools can work on one disk.
"""

from .common import ComposeError
from .descriptor import load_descriptor, parse_descriptor
from .build import build_image
from .cache import build_cached, content_key, open_composed
from .session import ComposedSession
from .writeback import write_back

__all__ = [
    "ComposeError", "load_descriptor", "parse_descriptor", "build_image",
    "build_cached", "content_key", "open_composed", "ComposedSession", "write_back",
]
