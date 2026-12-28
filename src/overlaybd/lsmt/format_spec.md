# Overlaybd read-only layer blob format
## Overview
Each layer blob consists of 4 sections, namely header, data, index and trailer,
as described below.

| Section | Size (bytes) | Description |
|  :---:  |    :----:    | :---        |
| header  |     4096     | file header |
|  data   |   variable   | raw data (over) written in the layer |
|  index  |   variable   | a table that associates logical block addressing (LBA) with raw data |
| trailer |     4096     | file trailer (similar to header) |

## header
The format of header is described as below. All fields are little-endian.

|  Field  | Offset (bytes) | Size (bytes) | Description |
|  :---:  |    :----:      |    :----:    | :---        |
| magic0  |       0        |      8       | "LSMT\0\1\2" (and an implicit '\0') |
| magic1  |       8        |      16      | 65 7E 63 D2, 94 44 08 4C, A2 D2 C8 EC, 4F CF AE 8A |
|  size   |      24        |   uint32_t   | size of the header struct (390), excluding the tail padding |
| flags   |      28        |   uint32_t   | bits for flags* (see later for details) |
| index_offset | 32        |   uint64_t   | index offset |
| index_size   | 40        |   uint64_t   | index size |
| virtual_size | 48        |   uint64_t   | virtual size of the image that users see |
| uuid    |      56        |      37      | a string that identifies this blob |
| parent_uuid  | 93        |      37      | a string that identifies the parent (previous) blob |
| from    |      130       |   uint8_t    | deprecated |
| to      |      131       |   uint8_t    | deprecated |
| version |      132       |   uint8_t    | version of this blob |
| sub_version  | 133       |   uint8_t    | sub-version of this blob |
| user_tag     | 134       |     256      | commit message (user-defined text) |
| reserved     | 390       |     3706     | reserved space for future use (offset 390 ~ 4095), should be 0 |

**flags:**

|    Field    | Offset (bits) | Description |
|    :---:    |    :----:     | :---        |
|  is_header  |       0       | header (1) or trailer (0) |
|     type    |       1       | this is a data file (1) or index file (0) |
|    sealed   |       2       | this file is sealed (1) or not (0) |
|   gc_layer  |       3       | this is a gc layer (1) or normal layer (0) |
|  sparse_rw  |       4       | this is a sparse rw layer |
|  hybrid_rw  |       5       | this is a hybrid rw layer |
|   reserved  |      6~31     | reserved for future use; must be 0s |


## raw data
This section do not have a perticular format. The data stored in this section is
supposed to be referenced by the index entries. And it's possible for this section
to contain garbage data blocks that are not referenced by the any entry of the
index.

Compaction groups local data by logical 4 KiB page. Each logical page with
local data occupies one complete physical page, preserving the offset within
the page (`moffset % 8 == offset % 8`). Multiple extents in the same logical
page share that physical page. Unmapped bytes are zero-filled without adding
index entries, so holes still fall through to lower layers. Explicit zero
extents remain index-only, and remote mappings keep their original offsets.
The index starts on a 4096-byte boundary. Mapping units remain 512-byte
sectors and the wire format is unchanged.

A complete logical page backed by local data can then be mapped directly from
an uncompressed layer file, even when its data came from several input
extents. Pages that still require data from lower layers or remote sources
need assembly. Existing layers are not realigned.


## index
The index section is a table that associates logical block addressing (LBA) with
raw data. Its format is simply a *sorted* array of *non-overlapping* record entries.
Each entry is a 128-bit struct defined as below:

|  Field  | Offset (bits)  | Size (bits)  |     Type     | Description |
|  :---:  |    :----:      |    :----:    |    :----:    | :---        |
| offset  |       0        |      50      |   uint64_t   | logical block addressing (in unit of 512-byte sector) |
| length  |      50        |      14      |   uint32_t   | length of the mapping (in unit of 512-byte sector) |
| moffset |      64        |      55      |   uint64_t   | mapped block addressing in the blob (in unit of 512-byte sector) |
| zeroed  |      119       |      1       |     bool     | whether the block is all zero (without actual mapping)  |
|   tag   |      120       |      8       |   uint8_t    | runtime usage only, should be 0 on-disk (except for WarpFile, see later) |

## trailer
An updated edition of header, in the same format. Trailer is useful in
append-only storage during creation of the blob. Use trailer whenever
possible.

## WarpFile format
WarpFile (also known as turboOCIv1) is a special case of the read-only layer:
it allows a layer to offload most of its content to a read-only *target file*
(e.g. the original tar blob) and to store only file system meta-data within
the layer itself. This makes the layer blob very small.

The layer blob has exactly the same layout (header, data, index and trailer)
as described above, with only the following differences:

- The `tag` field of the index entries is meaningful on disk:

| tag | Data location | moffset |
| :---: | :--- | :--- |
|  0  | this blob's data section, as usual | offset in this blob (in unit of 512-byte sector) |
|  1  | the target file | offset in the target file's content, i.e. the decompressed stream if the target is gzipped (in unit of 512-byte sector) |

- Ranges stored in the target file occupy no space in the data section of the layer blob.
- Adjacent entries are merged only if they have the same `tag`.
- The blob is *not* self-contained: it must be opened together with the target file.
- The target file can be optionally remote and/or gzipped, and in
  these cases it must be opened with corresponding processing modules
  that support remote access and decompression at random offsets.

Note that warfile is not flagged in the header section. So the
reader / parser has to tell it from the index.

# Overlaybd writable layer formats

There are 2 types of writable format defined in overlaybd -- append-only and sparse.

## Append-only format

The append-only writable layer has 2 files, one is for appending data,
and the other is for appending index. Both of them is structured as
a header followed by raw data or index, as described below.

| Section | Size (bytes) | Description |
|  :---:  |    :----:    | :---        |
| header  |     4096     | file header |
| payload |   variable   | raw data or index |

The `sealed` and `sparse_rw` flags are set to 0 (false) in both headers.

The index entries have the same format as defined in previous section,
except that they are not sorted and may have overlap. The field `moffset`
points to location in the coresspoding data file.

## Sparse format

The sparse writable layer has only 1 sparse file, structured as
a header followed by raw data, as described below.

| Section | Size (bytes) | Description |
|  :---:  |    :----:    | :---        |
| header  |     4096     | file header |
| raw data| virtual_size | sparse region; unwritten areas do not occupy disk space |

The `sparse_rw` flag is set to 1 (true) in the header.
The payload part of the file is initialized as a sparse region that
is as large as the `virtual_size` of the image, without occupying
disk space. Data will be written to coressponding locations with
`pwrite` operations. The file must be placed on a file system that
supports sparseness and random write. The offsets have a simple equation:

```
I/O_offset = file_header_size + disk_LBA * sector_size
```
