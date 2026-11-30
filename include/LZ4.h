#pragma once

// LZ4 compress/decompress matching the binary symbols LZ4_compress / LZ4_uncompress.
// Format is standard LZ4 block (no frame header). Used by GridData chunk storage.

// Worst-case output size for a block of isize bytes.
int LZ4CompressBound(int isize);

// Compress isize bytes from source into dest (must hold LZ4CompressBound(isize)).
// Returns compressed size in bytes.
int LZ4Compress(const char* source, char* dest, int isize);

// Decompress into dest of exactly osize bytes.
// Returns bytes consumed from source, or negative on error.
int LZ4Uncompress(const char* source, char* dest, int osize);
