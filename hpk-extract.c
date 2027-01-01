#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <zlib.h>
#include <stdio.h>

#ifdef _WIN32
#include <direct.h>
#define MKDIR(d) _mkdir(d)
#define PATH_SEP "\\"
#else
#define MKDIR(d) mkdir(d, 0755)
#define PATH_SEP "/"
#endif

typedef struct {
  int32_t sizeCompressed;
  int32_t start;
  int32_t sizeUncompressed;
  float unknown;
  char *name;
} Subfile;

static uint8_t *nameTable = NULL;
static size_t nameTableSize = 0;

// Read exactly n bytes, return 0 on success
static int read_exact(FILE *f, void *buf, size_t n) {
  return fread(buf, 1, n, f) == n ? 0 : -1;
}

static int32_t read_int32(FILE *f) {
  int32_t v;
  read_exact(f, &v, 4);
  return v;
}

static int16_t read_int16(FILE *f) {
  int16_t v;
  read_exact(f, &v, 2);
  return v;
}

// Inflate raw deflate data (no zlib header) into a buffer
static uint8_t *inflate_raw(const uint8_t *src, size_t srcLen, size_t *outLen) {
  z_stream zs;
  memset(&zs, 0, sizeof(zs));

  // Negative windowBits = raw deflate (no header)
  if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
    return NULL;
  }

  zs.next_in = (Bytef *)src;
  zs.avail_in = (uInt)srcLen;

  size_t cap = srcLen * 4 + 1024;
  uint8_t *out = malloc(cap);
  if (!out) {
    inflateEnd(&zs);
    return NULL;
  }

  size_t total = 0;
  int ret;
  do {
    if (total >= cap) {
      cap *= 2;
      uint8_t *tmp = realloc(out, cap);
      if (!tmp) {
        free(out);
        inflateEnd(&zs);
        return NULL;
      }
      out = tmp;
    }
    zs.next_out = out + total;
    zs.avail_out = (uInt)(cap - total);
    ret = inflate(&zs, Z_NO_FLUSH);
    total = cap - zs.avail_out;
  } while (ret == Z_OK);

  inflateEnd(&zs);

  if (ret != Z_STREAM_END && ret != Z_BUF_ERROR) {
    free(out);
    return NULL;
  }

  *outLen = total;
  return out;
}

// Read length-prefixed raw deflate stream and inflate it
static uint8_t *read_deflate_block(FILE *f, int32_t blockSize, size_t *outLen) {
  // First 2 bytes are skipped (as in original: nameSize - 2 / sizeCompressed -
  // 2)
  int16_t skip = read_int16(f);
  (void)skip;

  size_t dataLen = (size_t)(blockSize - 2);
  uint8_t *compressed = malloc(dataLen);
  if (!compressed)
    return NULL;

  if (read_exact(f, compressed, dataLen) != 0) {
    free(compressed);
    return NULL;
  }

  uint8_t *result = inflate_raw(compressed, dataLen, outLen);
  free(compressed);
  return result;
}

static char *get_name(int32_t start) {
  // Scan null-terminated string from nameTable at offset
  size_t i = (size_t)start;
  size_t len = 0;
  while (i + len < nameTableSize && nameTable[i + len] != 0)
    len++;

  char *name = malloc(len + 1);
  if (!name)
    return NULL;
  memcpy(name, nameTable + i, len);
  name[len] = '\0';
  return name;
}

// Recursive mkdir -p
static void mkdir_p(const char *path) {
  char tmp[1024];
  strncpy(tmp, path, sizeof(tmp) - 1);
  tmp[sizeof(tmp) - 1] = '\0';

  for (char *p = tmp + 1; *p; p++) {
    if (*p == '/' || *p == '\\') {
      char saved = *p;
      *p = '\0';
      MKDIR(tmp);
      *p = saved;
    }
  }
  MKDIR(tmp);
}

int main(int argc, char **argv) {
  if (argc < 2) {
    fprintf(stderr, "Usage: %s <file.hpk>\n", argv[0]);
    return 1;
  }

  FILE *f = fopen(argv[1], "rb");
  if (!f) {
    fprintf(stderr, "Cannot open %s\n", argv[1]);
    return 1;
  }

  // Check magic "HPK\0"
  char magic[4];
  if (read_exact(f, magic, 4) != 0 || memcmp(magic, "HPK\0", 4) != 0) {
    fprintf(stderr, "This is not a Heat Engine HPK file.\n");
    fclose(f);
    return 1;
  }

  read_int32(f); // 1
  int32_t fileCount = read_int32(f);
  int32_t filesStart = read_int32(f);
  read_int32(f); // 1
  read_int32(f);
  int32_t nameSize = read_int32(f);

  // Read and inflate name table
  uint8_t *nameData = read_deflate_block(f, nameSize, &nameTableSize);
  if (!nameData) {
    fprintf(stderr, "Failed to decompress name table.\n");
    fclose(f);
    return 1;
  }
  nameTable = nameData;

  // Read subfile table
  Subfile *subfiles = calloc(fileCount, sizeof(Subfile));
  if (!subfiles) {
    free(nameTable);
    fclose(f);
    return 1;
  }

  for (int i = 0; i < fileCount; i++) {
    subfiles[i].sizeCompressed = read_int32(f);
    subfiles[i].start = read_int32(f);
    subfiles[i].sizeUncompressed = read_int32(f);
    read_exact(f, &subfiles[i].unknown, 4);
    int32_t nameStart = read_int32(f);
    subfiles[i].name = get_name(nameStart);
  }

  // Build output directory path
  char outPath[1024];
  char inputCopy[1024];
  strncpy(inputCopy, argv[1], sizeof(inputCopy) - 1);
  inputCopy[sizeof(inputCopy) - 1] = '\0';

  // Strip extension
  char *dot = strrchr(inputCopy, '.');
  if (dot)
    *dot = '\0';

  // Extract basename (for output dir, matching
  // Path.GetFileNameWithoutExtension)
  char *base = strrchr(inputCopy, '/');
#ifdef _WIN32
  char *base2 = strrchr(inputCopy, '\\');
  if (base2 && (!base || base2 > base))
    base = base2;
#endif
  const char *baseName = base ? base + 1 : inputCopy;

  // Output dir = dirname(input) / basename(input without ext)
  char dirCopy[1024];
  strncpy(dirCopy, argv[1], sizeof(dirCopy) - 1);
  dirCopy[sizeof(dirCopy) - 1] = '\0';
  char *lastSep = strrchr(dirCopy, '/');
#ifdef _WIN32
  char *lastSep2 = strrchr(dirCopy, '\\');
  if (lastSep2 && (!lastSep || lastSep2 > lastSep))
    lastSep = lastSep2;
#endif
  if (lastSep) {
    *lastSep = '\0';
    snprintf(outPath, sizeof(outPath), "%s/%s", dirCopy, baseName);
  } else {
    snprintf(outPath, sizeof(outPath), "%s", baseName);
  }

  // Seek to files section
  fseek(f, filesStart, SEEK_SET);

  for (int i = 0; i < fileCount; i++) {
    Subfile *sf = &subfiles[i];
    if (!sf->name)
      continue;

    // Full output path
    char fullPath[2048];
    snprintf(fullPath, sizeof(fullPath), "%s/%s", outPath, sf->name);

    // Ensure parent directory exists
    char parentPath[2048];
    strncpy(parentPath, fullPath, sizeof(parentPath) - 1);
    parentPath[sizeof(parentPath) - 1] = '\0';
    char *slash = strrchr(parentPath, '/');
    if (slash) {
      *slash = '\0';
      mkdir_p(parentPath);
    }

    FILE *out = fopen(fullPath, "wb");
    if (!out) {
      fprintf(stderr, "Cannot create %s\n", fullPath);
      continue;
    }

    if (sf->sizeCompressed == sf->sizeUncompressed) {
      // Stored uncompressed
      uint8_t *buf = malloc((size_t)sf->sizeUncompressed);
      if (buf) {
        read_exact(f, buf, (size_t)sf->sizeUncompressed);
        fwrite(buf, 1, (size_t)sf->sizeUncompressed, out);
        free(buf);
      }
    } else {
      // Deflate-compressed
      size_t outLen = 0;
      uint8_t *data = read_deflate_block(f, sf->sizeCompressed, &outLen);
      if (data) {
        fwrite(data, 1, outLen, out);
        free(data);
      } else {
        fprintf(stderr, "Failed to decompress %s\n", sf->name);
      }
    }

    fclose(out);
  }

  // Cleanup
  for (int i = 0; i < fileCount; i++)
    free(subfiles[i].name);
  free(subfiles);
  free(nameTable);
  fclose(f);

  return 0;
}
