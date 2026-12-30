1) add new disk image creation (single partition whole disk by default + any multi-partition valid combination), any supported FS or reserving partitions, optional format with selected FS. design first
2) We need command to print any paritition stats - size, free, used, fs type, label, any other stats per partition, including total folders / file counts etc. Maybe something like:
amidisk info image.adf, it will print all info as it does now, but for partitions it will print: 
    Part:     3 2.51GB   2GB free  320MB used  PFS3  "workbench"
    Part:     4 1.91GB   0B free  1.91GB used  SFS   "games"
3) if we specify partition locator then we'll print more detailed information about each partition
4) Image containers, what is missing:
    - VHDX: writing. Every change of the metadata has to go through the log with CRC-32C, otherwise a crash destroys the image. Reading an image with a log to replay is refused for the same reason. Differencing VHDX: needs the parent locator and the sector bitmap blocks.
    - Differencing VHD: writing. Reading is checked with self-made images only, because qemu-img does not know the format: test with an image made by Windows.
    - VDI differencing images: the parent is found through the registry of VirtualBox (by UUID), not by a file name in the image.
    - VMDK: writing to images with a parent; the ESX formats COWD and SESparse.
    - qcow2: encrypted images (LUKS needs AES, not worth it without a dependency) and external data files. Written clusters are never compressed. Freed clusters are used again but not cut out of the host file.
    - CHD: versions 1 to 4, images with a parent, writing.
    - DMS: encrypted files. ADZ/HDZ/DMS: writing.
    - `create` makes raw images only.
    - No lock against an emulator that uses the image at the same time.
