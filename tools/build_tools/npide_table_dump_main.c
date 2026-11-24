/* SPDX-License-Identifier: MIT
 * v1.3.0 (SR-17 / SIZE-R8-01): build-time Tree-sitter parse-table dumper.
 *
 * This translation unit is NOT part of the shipped executable. CMake generates a
 * tiny wrapper that defines NPIDE_DUMP_PARSER_C (path of the grammar's generated
 * parser.c) plus the NPIDE_DUMP_ARRAYS X-macro list (every large, pointer-free
 * static table in declaration order), and then includes this file.
 *
 * The dumper writes:
 *   argv[1] = compressed payload (Windows Compression API, MSZIP);
 *   argv[2] = manifest JSON describing each table's name, byte size, element
 *             size and element count in payload order.
 *
 * Before writing, the payload is inflated again and compared byte-for-byte with
 * the in-memory tables, so a broken compression can never reach the build.
 */
#include <windows.h>
#include <compressapi.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef NPIDE_DUMP_PARSER_C
#error "NPIDE_DUMP_PARSER_C must be defined by the generated wrapper"
#endif
#ifndef NPIDE_DUMP_GRAMMAR
#error "NPIDE_DUMP_GRAMMAR must be defined by the generated wrapper"
#endif
#ifndef NPIDE_DUMP_ARRAYS
#error "NPIDE_DUMP_ARRAYS must be defined by the generated wrapper"
#endif

#include NPIDE_DUMP_PARSER_C

typedef struct NpideDumpTable {
    const char *name;
    const void *data;
    size_t bytes;
    size_t elementBytes;
} NpideDumpTable;

#define NPIDE_TABLE_ENTRY(name) {#name, (const void *)(name), sizeof(name), sizeof((name)[0])},
static const NpideDumpTable kTables[] = {NPIDE_DUMP_ARRAYS(NPIDE_TABLE_ENTRY)};
#undef NPIDE_TABLE_ENTRY

static const size_t kTableCount = sizeof(kTables) / sizeof(kTables[0]);

static void jsonWriteEscapedString(FILE *out, const char *text) {
    fputc('"', out);
    for (const unsigned char *cursor = (const unsigned char *)text; *cursor != 0; ++cursor) {
        const unsigned char ch = *cursor;
        if (ch == '"' || ch == '\\') {
            fputc('\\', out);
            fputc(ch, out);
        } else if (ch < 0x20) {
            fprintf(out, "\\u%04x", (unsigned)(ch));
        } else {
            fputc(ch, out);
        }
    }
    fputc('"', out);
}

static int writeWholeFile(const char *path, const void *data, size_t size) {
    FILE *out = fopen(path, "wb");
    if (out == NULL) {
        fprintf(stderr, "npide dump: cannot open %s\n", path);
        return 0;
    }
    size_t written = (size == 0) ? 0 : fwrite(data, 1, size, out);
    const int closed = fclose(out);
    if (written != size || closed != 0) {
        fprintf(stderr, "npide dump: short write %s (%zu/%zu)\n", path, written, size);
        return 0;
    }
    return 1;
}

static int verifyRoundTrip(const void *packed, size_t packedSize, const void *payload,
                           size_t total) {
    DECOMPRESSOR_HANDLE decompressor = NULL;
    if (CreateDecompressor(COMPRESS_ALGORITHM_MSZIP, NULL, &decompressor) == FALSE) {
        fprintf(stderr, "npide dump: CreateDecompressor failed (error %lu)\n",
                (unsigned long)GetLastError());
        return 0;
    }
    void *check = malloc(total == 0 ? 1 : total);
    if (check == NULL) {
        CloseDecompressor(decompressor);
        return 0;
    }
    SIZE_T written = 0;
    const BOOL ok = Decompress(decompressor, packed, packedSize, check, total, &written);
    CloseDecompressor(decompressor);
    int same = 0;
    if (ok != FALSE && written == total && memcmp(check, payload, total) == 0) same = 1;
    free(check);
    if (!same) {
        fprintf(stderr, "npide dump: compressed round-trip mismatch for %s\n",
                NPIDE_DUMP_GRAMMAR);
    }
    return same;
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr,
                "usage: %s <tables.bin> <tables.json>\n"
                "  dumps the compressed Tree-sitter parse tables of %s\n",
                argv[0], NPIDE_DUMP_GRAMMAR);
        return 2;
    }
    const char *blobPath = argv[1];
    const char *manifestPath = argv[2];

    size_t total = 0;
    for (size_t index = 0; index < kTableCount; ++index) {
        total += kTables[index].bytes;
    }
    unsigned char *payload = (unsigned char *)malloc(total == 0 ? 1 : total);
    if (payload == NULL) {
        fprintf(stderr, "npide dump: out of memory (%zu bytes)\n", total);
        return 3;
    }
    size_t offset = 0;
    for (size_t index = 0; index < kTableCount; ++index) {
        memcpy(payload + offset, kTables[index].data, kTables[index].bytes);
        offset += kTables[index].bytes;
    }

    COMPRESSOR_HANDLE compressor = NULL;
    if (CreateCompressor(COMPRESS_ALGORITHM_MSZIP, NULL, &compressor) == FALSE) {
        fprintf(stderr, "npide dump: CreateCompressor failed (error %lu)\n",
                (unsigned long)GetLastError());
        free(payload);
        return 4;
    }
    size_t capacity = total + total / 8 + 65536;
    void *packed = malloc(capacity);
    if (packed == NULL) {
        CloseCompressor(compressor);
        free(payload);
        return 3;
    }
    SIZE_T packedSize = 0;
    if (Compress(compressor, payload, total, packed, capacity, &packedSize) == FALSE) {
        fprintf(stderr, "npide dump: Compress failed (error %lu, capacity %zu)\n",
                (unsigned long)GetLastError(), capacity);
        CloseCompressor(compressor);
        free(packed);
        free(payload);
        return 4;
    }
    CloseCompressor(compressor);

    if (!verifyRoundTrip(packed, packedSize, payload, total)) {
        free(packed);
        free(payload);
        return 5;
    }

    if (!writeWholeFile(blobPath, packed, packedSize)) {
        free(packed);
        free(payload);
        return 6;
    }

    FILE *manifest = fopen(manifestPath, "wb");
    if (manifest == NULL) {
        fprintf(stderr, "npide dump: cannot open %s\n", manifestPath);
        free(packed);
        free(payload);
        return 6;
    }
    fputs("{\n  \"grammar\": ", manifest);
    jsonWriteEscapedString(manifest, NPIDE_DUMP_GRAMMAR);
    fprintf(manifest, ",\n  \"payload_bytes\": %zu,\n  \"compressed_bytes\": %zu,\n",
            total, (size_t)packedSize);
    fputs("  \"tables\": [\n", manifest);
    for (size_t index = 0; index < kTableCount; ++index) {
        fputs("    {\"name\": ", manifest);
        jsonWriteEscapedString(manifest, kTables[index].name);
        fprintf(manifest, ", \"bytes\": %zu, \"element_bytes\": %zu, \"count\": %zu}",
                kTables[index].bytes, kTables[index].elementBytes,
                kTables[index].elementBytes == 0 ? 0
                                                 : kTables[index].bytes / kTables[index].elementBytes);
        fputs((index + 1 == kTableCount) ? "\n" : ",\n", manifest);
    }
    fputs("  ]\n}\n", manifest);
    const int closed = fclose(manifest);
    if (closed != 0) {
        fprintf(stderr, "npide dump: cannot finish %s\n", manifestPath);
        free(packed);
        free(payload);
        return 6;
    }

    printf("npide dump: %-28s tables=%2zu payload=%8zu B compressed=%8zu B ratio=%5.2fx\n",
           NPIDE_DUMP_GRAMMAR, kTableCount, total, (size_t)packedSize,
           packedSize == 0 ? 0.0 : (double)total / (double)packedSize);
    free(packed);
    free(payload);
    return 0;
}
