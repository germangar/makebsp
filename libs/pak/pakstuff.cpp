/*
===========================================================================
Copyright (C) 1999-2005 Id Software, Inc.

This file is part of Quake III Arena source code.

Quake III Arena source code is free software; you can redistribute it
and/or modify it under the terms of the GNU General Public License as
published by the Free Software Foundation; either version 2 of the License,
or (at your option) any later version.

Quake III Arena source code is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Foobar; if not, write to the Free Software
Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
===========================================================================
*/

#include "pakstuff.h"
#include "../common/cmdlib.h"
#include "../common/mathlib.h"

#ifdef _WIN32
#include "io.h"
#include <windows.h>
#else
#include <unistd.h>
#include <dirent.h>
#include <strings.h>
#include <ctype.h>

#define stricmp strcasecmp
#define strnicmp strncasecmp
#define strcmpi strcasecmp

#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif

static inline char* strlwr(char* s) {
    char* tmp = s;
    for (; *tmp; ++tmp) {
        *tmp = tolower((unsigned char)*tmp);
    }
    return s;
}
#endif

#include "unzip.h"

// #include "cmdlib.h"
#include "str.h"

int m_nPAKIndex;
FILE *pakfile[16];
struct PACKDirectory pakdir;
PACKDirPtr pakdirptr = &pakdir;
UInt16 dirsize;
boolean pakopen = false;
int f_type;
DIRECTORY *paktextures = NULL;
boolean HavePakColormap;
UInt32 PakColormapOffset;
UInt32 PakColormapSize;
DIRECTORY *dirhead = NULL;
boolean g_bPK3 = false;

/* Primary package extension (lowercase, leading dot). ".pk3" is always scanned
   as a fallback even when the game profile uses another extension (e.g. ".dpk"). */
static char g_pakExtPrimary[16] = ".pk3";
char g_strBasePath[1024];

struct PK3FileInfo {
  unzFile m_zFile;
  char *m_pName;
  char *m_pBasePath;
  unz_s m_zInfo;
  long m_lSize;
  PK3FileInfo() : m_zFile(NULL), m_pName(NULL), m_pBasePath(NULL), m_lSize(0) {}
  ~PK3FileInfo() { delete[] m_pName; delete[] m_pBasePath; }
  bool operator==(const PK3FileInfo &rhs) const {
    return strcmp(m_pName, rhs.m_pName) == 0;
  }
};

#define __PATHSEPERATOR '/'


// Removed LogFile class and g_LogFile initialization

template <class T> class StrPtr : public Str {
protected:
  T *m_pPtr;
  StrPtr() { m_pPtr = NULL; }

  StrPtr(const char *pStr, T *p) : Str(pStr) { m_pPtr = p; }

  T *Ptr() { return m_pPtr; }

  T &Ref() { return *m_pPtr; }
};
// PtrList
// a list of ptrs
//
template <class T> class PtrList {
protected:
  T *m_pPtr;
  PtrList *m_pNext;

public:
  PtrList() {
    m_pNext = NULL;
    m_pPtr = NULL;
  }

  PtrList(T *ip) {
    m_pNext = NULL;
    m_pPtr = ip;
  }

  virtual ~PtrList() { delete m_pPtr; }

  PtrList *Next() { return m_pNext; }

  void Add(T *ip) {
    PtrList *newNode = new PtrList(ip);
    newNode->m_pNext = m_pNext;
    m_pNext = newNode;
  }

  void Remove() {
    PtrList *p = m_pNext;
    if (p) {
      while (p->m_pNext != this && p->m_pNext != NULL) {
        p = p->m_pNext;
      }
      if (p->m_pNext == this) {
        p->m_pNext = m_pNext;
      }
    }
  }

  virtual PtrList *Find(T *ip) {
    PtrList *p = m_pNext;
    while (p) {
      if (*p->m_pPtr == *ip) {
        return p;
      }
      p = p->m_pNext;
    }
    return NULL;
  }

  // remove vp from the list
  void Remove(T *ip) {
    PtrList *p = Find(ip);
    if (p) {
      p->Remove();
    }
  }

  T *Ptr() { return m_pPtr; }

  T &Ref() { return *m_pPtr; }

  void RemoveAll() {
    PtrList *p = m_pNext;
    while (p) {
      PtrList *p2 = p;
      p = p->m_pNext;
      delete p2;
    }
    m_pNext = NULL;
  }
};

typedef PtrList<unzFile> ZFileList;
typedef PtrList<Str> StrList;
typedef PtrList<PK3FileInfo> PK3List;

StrList g_PK3TexturePaths;
PK3List g_PK3Files;
ZFileList g_zFiles;
#define WORK_LEN 1024
#define TEXTURE_PATH "textures"
#define PATH_SEPERATORS "/\\:\0"

char *__StrDup(char *pStr) {
  if (pStr) {
    return strcpy(new char[strlen(pStr) + 1], pStr);
  }
  return NULL;
}

char *__StrDup(const char *pStr) {
  if (pStr) {
    return strcpy(new char[strlen(pStr) + 1], pStr);
  }
  return NULL;
}

#define MEM_BLOCKSIZE 4096
void *__qblockmalloc(size_t nSize) {
  void *b;
  // round up to threshold
  int nAllocSize = nSize % MEM_BLOCKSIZE;
  if (nAllocSize > 0) {
    nSize += MEM_BLOCKSIZE - nAllocSize;
  }
  b = malloc(nSize + 1);
  if (!b) {
      Error("Fatal: __qblockmalloc failed to allocate %zu bytes", nSize + 1);
  }
  memset(b, 0, nSize);
  return b;
}

void *__qmalloc(size_t nSize) {
  void *b;
  b = malloc(nSize + 1);
  if (!b) {
      Error("Fatal: __qmalloc failed to allocate %zu bytes", nSize + 1);
  }
  memset(b, 0, nSize);
  return b;
}

/*
====================
Extract file parts
====================
*/
void __ExtractFilePath(const char *path, char *dest) {
  const char *src;

  src = path + strlen(path) - 1;

  //
  // back up until a \ or the start
  //
  while (src != path && *(src - 1) != __PATHSEPERATOR)
    src--;

  memcpy(dest, path, src - path);
  dest[src - path] = 0;
}

void __ExtractFileName(const char *path, char *dest) {
  const char *src;

  src = path + strlen(path) - 1;

  //
  // back up until a \ or the start
  //
  while (src != path && *(src - 1) != '/' && *(src - 1) != '\\')
    src--;

  while (*src) {
    *dest++ = *src++;
  }
  *dest = 0;
}

void __ExtractFileBase(const char *path, char *dest) {
  const char *src;

  src = path + strlen(path) - 1;

  //
  // back up until a \ or the start
  //
  while (src != path && *(src - 1) != '/' && *(src - 1) != '\\')
    src--;

  while (*src && *src != '.') {
    *dest++ = *src++;
  }
  *dest = 0;
}

void __ExtractFileExtension(const char *path, char *dest) {
  const char *src;

  src = path + strlen(path) - 1;

  //
  // back up until a . or the start
  //
  while (src != path && *(src - 1) != '.')
    src--;
  if (src == path) {
    *dest = 0; // no extension
    return;
  }

  strcpy(dest, src);
}

void __ConvertDOSToUnixName(char *dst, const char *src) {
  if (!src || !dst) return;
  int count = 0;
  while (*src && count < WORK_LEN - 1) {
    if (*src == '\\')
      *dst = '/';
    else
      *dst = *src;
    dst++;
    src++;
    count++;
  }
  *dst = 0;
}

void AddSlash(Str &str) {
  int nLen = str.GetLength();
  if (nLen > 0) {
    const char *buffer = str.GetBuffer();
    if (buffer && buffer[nLen - 1] != '\\' && buffer[nLen - 1] != '/')
      str += '/';
  }
}

void FindReplace(Str &strContents, const char *pTag, const char *pValue) {
  if (!pTag || !pTag[0]) return;
  if (strcmp(pTag, pValue) == 0)
    return;
  for (int nPos = strContents.Find(pTag); nPos >= 0;
       nPos = strContents.Find(pTag)) {
    int nRightLen = strContents.GetLength() - (int)strlen(pTag) - nPos;
    Str strLeft(strContents.Left(nPos));
    Str strRight(strContents.Right(nRightLen));
    strLeft += pValue;
    strLeft += strRight;
    strContents = strLeft;
  }
}

void ProgError(const char *errstr, ...) {
  va_list args;

  va_start(args, errstr);
  printf("\nProgram Error: *** ");
  vprintf(errstr, args);
  printf(" ***\n");
  fflush(stdout);
  va_end(args);
  exit(5);
}

boolean ReadBytes(FILE *file, void *addr, UInt32 size) {
  if (!file || !addr) return false;
  while (size > 0x8000) {
    if (fread(addr, 1, 0x8000, file) != 0x8000)
      return false;
    addr = (char *)addr + 0x8000;
    size -= 0x8000;
  }
  if (fread(addr, 1, size, file) != size)
    return false;
  return true;
}
int ReadMagic(FILE *file) {
  UInt8 buf[4];

  if (ReadBytes(file, buf, 4) == FALSE)
    return FTYPE_ERROR;
  if (!strncmp(reinterpret_cast<const char *>(&buf[0]), "IWAD", 4))
    return FTYPE_IWAD;
  if (!strncmp(reinterpret_cast<const char *>(&buf[0]), "PWAD", 4))
    return FTYPE_PWAD;
  if (!strncmp(reinterpret_cast<const char *>(&buf[0]), "PACK", 4))
    return FTYPE_PACK;
  if (!strncmp(reinterpret_cast<const char *>(&buf[0]), "WAD2", 4))
    return FTYPE_WAD2;
  if (buf[0] == 0x17 && buf[1] == 0 && buf[2] == 0 && buf[3] == 0)
    return FTYPE_BSP;
  if (!strncmp(reinterpret_cast<const char *>(&buf[0]), "IDPO", 4))
    return FTYPE_MODEL;
  if (!strncmp(reinterpret_cast<const char *>(&buf[0]), "IDSP", 4))
    return FTYPE_SPRITE;
  if (!strncmp(reinterpret_cast<const char *>(&buf[0]), "RIFF", 4))
    return FTYPE_WAV;
  if (!strncmp(reinterpret_cast<const char *>(&buf[0]), ".snd", 4))
    return FTYPE_AU;
  if (buf[0] == 'P') {
    if (buf[1] == '1')
      return FTYPE_PBM_ASC;
    if (buf[1] == '2')
      return FTYPE_PGM_ASC;
    if (buf[1] == '3')
      return FTYPE_PPM_ASC;
    if (buf[1] == '4')
      return FTYPE_PBM_RAW;
    if (buf[1] == '5')
      return FTYPE_PGM_RAW;
    if (buf[1] == '6')
      return FTYPE_PPM_RAW;
  }
  if (buf[0] == 'B' && buf[1] == 'M')
    return FTYPE_BMP;
  if (!strncmp(reinterpret_cast<const char *>(&buf[0]), "GIF8", 4))
    return FTYPE_GIF;
  if (buf[0] == 0x0a && buf[1] == 0x05 && buf[2] == 0x01 && buf[3] == 0x08)
    return FTYPE_PCX;
  if (buf[0] == 0x89 && buf[1] == 'P' && buf[2] == 'N' && buf[3] == 'G')
    return FTYPE_PNG;
  return FTYPE_UNKNOWN;
}
FILE *OpenFileReadMagic(const char *filename, int *ftype_r) {
  FILE *f;

  *ftype_r = FTYPE_ERROR;
  if ((f = fopen(filename, "rb")) == NULL)
    return NULL;
  *ftype_r = ReadMagic(f);
  if (*ftype_r == FTYPE_ERROR) {
    fclose(f);
    return NULL;
  }
  return f;
}
boolean WriteBytes(FILE *file, void *addr, UInt32 size) {
  while (size > 0x8000) {
    if (fwrite(addr, 1, 0x8000, file) != 0x8000)
      return FALSE;
    addr = (char *)addr + 0x8000;
    size -= 0x8000;
  }
  if (fwrite(addr, 1, size, file) != size)
    return FALSE;
  return TRUE;
}
char *ConvertFilePath(char *filename) {
  char *cp;

  if (filename == NULL)
    ProgError("BUG: cannot convert a NULL pathname");
  for (cp = filename; *cp; cp++)
    if (*cp == '/' || *cp == '\\') {
#ifdef QEU_DOS
      *cp = '\\';
#else
      *cp = '/';
#endif
    }
  return filename;
}

/*
 * Read the PACK directory into memory.  The optional offset to the
 * start of the PACK file is given in "offset".  The number of files in
 * the directory is returned in *dirsize_r.
 */
PACKDirPtr ReadPACKDirectory(FILE *packfile, UInt32 offset, UInt16 *dirsize_r) {
  PACKDirPtr dir;
  UInt32 pos, size;
  UInt16 max, i;

  *dirsize_r = 0;
  if (packfile == NULL)
    return NULL;
  if ((fseek(packfile, offset, SEEK_SET) < 0) ||
      (ReadMagic(packfile) != FTYPE_PACK) ||
      (ReadInt32(packfile, &pos) == FALSE) ||
      (ReadInt32(packfile, &size) == FALSE) || (size == 0L) ||
      (size / sizeof(struct PACKDirectory) > 65535L) ||
      (fseek(packfile, offset + pos, SEEK_SET) < 0))
    return NULL;
  dir = (PACKDirPtr)__qmalloc(size);
  max = (UInt16)(size / sizeof(struct PACKDirectory));
  for (i = 0; i < max; i++) {
    if (ReadBytes(packfile, &dir[i], sizeof(struct PACKDirectory)) == FALSE) {
      free(dir);
      return NULL;
    }
    ConvertFilePath(dir[i].name);
    dir[i].offset = SwapInt32(dir[i].offset);
    dir[i].size = SwapInt32(dir[i].size);
  }
  *dirsize_r = max;
  return dir;
}

/*
 * Print the contents of the PACK directory in "outf".
 */
void DumpPACKDirectory(FILE *outf, PACKDirPtr dir, UInt16 dirsize) {
  UInt16 i;
  UInt32 sum;
  char buf[57];

  if (outf == NULL || dir == NULL || dirsize == 0)
    return;
  fprintf(outf, "num    offset     size    file name\n");
  fprintf(outf, "       (hex)      (dec)\n");
  sum = 0L;
  for (i = 0; i < dirsize; i++) {
    if (!strnicmp(dir[i].name, "textures", 8)) {
      strncpy(buf, dir[i].name, 56);
      buf[56] = '\0';
      fprintf(outf, "%3u  0x%08lx  %6ld   %s\n", i, dir[i].offset, dir[i].size,
              buf);
      sum += dir[i].size;
    }
  }
  fprintf(outf, "\nTotal size for %3u entries:  %7lu bytes.\n", dirsize, sum);
  fprintf(outf, "Size of the PACK directory:  %7lu bytes.\n",
          (UInt32)dirsize * (UInt32)sizeof(struct PACKDirectory));
  fprintf(outf, "Total (header + data + dir): %7lu bytes.\n",
          12L + sum + (UInt32)dirsize * (UInt32)sizeof(struct PACKDirectory));
}

void ClearFileList(FILELIST **list) {
  FILELIST *temp;

  while (*list) {
    temp = *list;
    *list = (*list)->next;
    free(temp);
  }
}

void ClearDirList(DIRLIST **list) {
  DIRLIST *temp;

  while (*list) {
    temp = *list;
    *list = (*list)->next;
    free(temp);
  }
}

DIRECTORY *FindPakDir(DIRECTORY *dir, char *name) {
  DIRECTORY *currentPtr;

  for (currentPtr = dir; currentPtr; currentPtr = currentPtr->next) {
    if (!stricmp(name, currentPtr->name)) {
      return currentPtr;
    }
  }
  return NULL;
}

// LoadPK3FileList
// ---------------
//
// This gets passed a file mask which we want to remove as
// we are only interested in the directory name and any given
// extension. Only handles explicit filenames or *.something
//
boolean LoadPK3FileList(FILELIST **filelist, const char *pattern) {
  char cSearch[WORK_LEN];
  __ConvertDOSToUnixName(cSearch, pattern);
  char cPath[WORK_LEN];
  char cExt[WORK_LEN];
  char cFile[WORK_LEN];
  char cWork[WORK_LEN];
  __ExtractFilePath(pattern, cPath);
  __ExtractFileName(pattern, cFile);
  __ExtractFileExtension(pattern, cExt);
  const char *pCompare = (strnicmp(cFile, "*.", 2) == 0) ? cExt : cFile;
  strcpy(cWork, cPath);
  sprintf(cPath, "textures/%s", cWork);

  PK3List *p = g_PK3Files.Next();
  while (p != NULL) {
    // qualify the path
    PK3FileInfo *pKey = p->Ptr();
    if (strstr(pKey->m_pName, cPath) && strstr(pKey->m_pName, pCompare)) {
      __ExtractFileName(pKey->m_pName, cWork);
      AddToFileListAlphabetized(filelist, cWork, 0, 0, false);
    }
    p = p->Next();
  }
  return (*filelist) != NULL;
}

boolean GetPackFileList(FILELIST **filelist, char *pattern) {
  char *str1, *str2;
  int i;
  DIRECTORY *dummy = paktextures;
  FILELIST *temp;

  if (!pakopen)
    return false;

  if (g_bPK3) {
    return LoadPK3FileList(filelist, pattern);
  }

  str1 = pattern;

  for (i = 0; pattern[i] != '\0'; i++) {
    if (pattern[i] == '\\')
      pattern[i] = '/';
  }

  while (strchr(str1, '/')) {
    str2 = strchr(str1, '/');
    *str2++ = '\0';
    dummy = FindPakDir(dummy, str1);
    if (!dummy)
      return false;
    str1 = str2;
  }
  for (temp = dummy->files; temp; temp = temp->next) {
    AddToFileListAlphabetized(filelist, temp->filename, temp->offset, 0, false);
  }
  return true;
}

boolean GetPackTextureDirs(DIRLIST **dirlist) {
  UInt16 i;
  char buf[57];

  if (!pakopen)
    return 1;

  if (g_bPK3) {
    StrList *pl = g_PK3TexturePaths.Next();
    while (pl != NULL) {
      AddToDirListAlphabetized(dirlist, pl->Ref(), 0);
      pl = pl->Next();
    }
    return true;
  }

  for (i = 0; i < dirsize; i++) {
    if (!strnicmp(pakdirptr[i].name, "textures", 8)) {
      strncpy(buf, &(pakdirptr[i].name[9]), 46);
      buf[46] = '\0';
      if (strchr(buf, '\\'))
        *strchr(buf, '\\') = '\0';
      else if (strchr(buf, '/'))
        *strchr(buf, '/') = '\0';
      else
        buf[46] = '\0';

      if (strchr(buf, '.'))
        continue;

      AddToDirListAlphabetized(dirlist, buf, 0);
    }
  }
  return true;
}

boolean AddToDirListAlphabetized(DIRLIST **list, char *dirname, int from) {
  DIRLIST *currentPtr, *previousPtr, *newPtr;

  strlwr(dirname);
  for (currentPtr = *list; currentPtr; currentPtr = currentPtr->next) {
    if (!stricmp(dirname, currentPtr->dirname)) {
      return false;
    }
  }
  previousPtr = NULL;
  currentPtr = *list;

  if ((newPtr = (DIRLIST *)__qmalloc(sizeof(DIRLIST))) == NULL)
    return false;

  strcpy(newPtr->dirname, dirname);
  newPtr->from = from;

  while (currentPtr != NULL && stricmp(dirname, currentPtr->dirname) > 0) {
    previousPtr = currentPtr;
    currentPtr = currentPtr->next;
  } // End while
  if (previousPtr == NULL) {
    newPtr->next = *list;
    *list = newPtr;
  } // End if
  else {
    previousPtr->next = newPtr;
    newPtr->next = currentPtr;
  } // End else
  return true;
}

boolean AddToFileListAlphabetized(FILELIST **list, char *filename,
                                  UInt32 offset, UInt32 size, boolean dirs) {
  FILELIST *currentPtr, *previousPtr, *newPtr;

  for (currentPtr = *list; currentPtr; currentPtr = currentPtr->next) {
    if (!stricmp(filename, currentPtr->filename)) {
      return false;
    }
  }
  previousPtr = NULL;
  currentPtr = *list;

  if ((newPtr = (FILELIST *)__qmalloc(sizeof(FILELIST))) == NULL)
    return false;

  strcpy(newPtr->filename, filename);
  newPtr->offset = offset;
  newPtr->size = size;

  while (currentPtr != NULL && stricmp(filename, currentPtr->filename) > 0) {
    previousPtr = currentPtr;
    currentPtr = currentPtr->next;
  } // End while
  if (previousPtr == NULL) {
    newPtr->next = *list;
    *list = newPtr;
  } // End if
  else {
    previousPtr->next = newPtr;
    newPtr->next = currentPtr;
  } // End else
  return true;
}

boolean PakLoadFile(const char *filename, void **bufferptr) {
  FILELIST *p = NULL;
  DIRECTORY *dummy;
  void *buffer;
  char *str1, *str2;

  if (!pakopen)
    return false;

  Str str(filename);
  __ConvertDOSToUnixName(str, str);

  dummy = paktextures;
  str1 = str;

  while (strchr(str1, '/')) {
    str2 = strchr(str1, '/');
    *str2++ = '\0';
    dummy = FindPakDir(dummy, str1);
    if (!dummy)
      return false;
    str1 = str2;
  }

  // FIXME: add error handling routines
  for (p = dummy->files; p; p = p->next) {
    if (!stricmp(str1, p->filename)) {
      if (fseek(pakfile[m_nPAKIndex], p->offset, SEEK_SET) < 0) {
        // Sys_Printf("Unexpected EOF in pakfile\n");
        return false;
      }
      if ((buffer = __qmalloc(p->size + 5)) == NULL)
        // Error("Could not allocate memory");

        if (fread(buffer, 1, p->size, pakfile[m_nPAKIndex]) != p->size) {
          // Sys_Printf("Error reading %s from pak\n", str1);
          free(buffer);
          return false;
        }
      *bufferptr = buffer;
      return true;
    }
  }
  return false;
}

int PakLoadAnyFile(const char *filename, void **bufferptr) {
  if (g_bPK3) {
    PK3FileInfo *pInfo;

    // Convert incoming filename to unix-style lowercase for comparison
    char unixFile[WORK_LEN];
    __ConvertDOSToUnixName(unixFile, filename);
    strlwr(unixFile);

    // Walk the PK3 file list
    PK3List *pList = g_PK3Files.Next();
    while (pList != NULL) {
      pInfo = pList->Ptr();
      if (!pInfo || !pInfo->m_pName) {
        pList = pList->Next();
        continue;
      }

      qboolean match = qfalse;

      // 1. Try relative match — only when the incoming path is truly bare (no directory prefix).
      // If unixFile contains a '/', it's an absolute-style path assembled by vfsLoadFile as
      // (vfsPaths[i] + relativePath). In that case we must NOT match against PK3 entries from
      // a different VFS path, so we fall through to the basePath-scoped absolute match below.
      if (strchr(unixFile, '/') == NULL && stricmp(unixFile, pInfo->m_pName) == 0) {
        match = qtrue;
      }
      // 2. Try absolute match — path-scoped: only matches entries whose basePath is a prefix
      // of the incoming absolute path, ensuring VFS priority order is respected.
      else if (pInfo->m_pBasePath) {
        char unixBase[WORK_LEN];
        __ConvertDOSToUnixName(unixBase, pInfo->m_pBasePath);
        strlwr(unixBase);
        int baseLen = strlen(unixBase);
        if (baseLen > 0 && unixBase[baseLen - 1] != '/') {
          strcat(unixBase, "/");
          baseLen++;
        }

        if (strnicmp(unixFile, unixBase, baseLen) == 0) {
          if (stricmp(unixFile + baseLen, pInfo->m_pName) == 0) {
            match = qtrue;
          }
        }
      }

      if (match) {
        if (!pInfo->m_zFile) {
          pList = pList->Next();
          continue;
        }
        unz_s savedState;
        memcpy(&savedState, pInfo->m_zFile, sizeof(unz_s));
        memcpy(pInfo->m_zFile, &pInfo->m_zInfo, sizeof(unz_s));

        if (unzOpenCurrentFile(pInfo->m_zFile) == UNZ_OK) {
          void *buffer = __qblockmalloc(pInfo->m_lSize + 1);
          int n = unzReadCurrentFile(pInfo->m_zFile, buffer, pInfo->m_lSize);
          
          if (n < pInfo->m_lSize) {
              Error("Incomplete read from archive for file %s (expected %ld, got %d)", pInfo->m_pName, pInfo->m_lSize, n);
          }

          *bufferptr = buffer;
          unzCloseCurrentFile(pInfo->m_zFile);

          memcpy(pInfo->m_zFile, &savedState, sizeof(unz_s));
          return n;
        }
        memcpy(pInfo->m_zFile, &savedState, sizeof(unz_s));
      }
      pList = pList->Next();
    }
    return -1;
  }

  for (int i = 0; i < dirsize; i++) {
    if (!stricmp(filename, pakdirptr[i].name)) {
      if (fseek(pakfile[m_nPAKIndex], pakdirptr[i].offset, SEEK_SET) >= 0) {
        void *buffer = __qmalloc(pakdirptr[i].size + 1);
        ((char *)buffer)[pakdirptr[i].size] = 0;
        if (fread(buffer, 1, pakdirptr[i].size, pakfile[m_nPAKIndex]) ==
            pakdirptr[i].size) {
          *bufferptr = buffer;
          return pakdirptr[i].size;
        }
      }
    }
  }
  return -1;
}

DIRECTORY *AddPakDir(DIRECTORY **dir, char *name) {
  DIRECTORY *currentPtr, *previousPtr, *newPtr;

  for (currentPtr = *dir; currentPtr; currentPtr = currentPtr->next) {
    if (!stricmp(name, currentPtr->name)) {
      return currentPtr;
    }
  }
  previousPtr = NULL;
  currentPtr = *dir;

  if ((newPtr = (DIRECTORY *)__qmalloc(sizeof(DIRECTORY))) == NULL)
    return NULL;

  strcpy(newPtr->name, name);
  newPtr->files = NULL;

  while (currentPtr != NULL && stricmp(name, currentPtr->name) > 0) {
    previousPtr = currentPtr;
    currentPtr = currentPtr->next;
  }
  if (previousPtr == NULL) {
    newPtr->next = *dir;
    *dir = newPtr;
  } else {
    previousPtr->next = newPtr;
    newPtr->next = currentPtr;
  }
  return newPtr;
}

// OpenPK3
// -------
// Opens a PK3 ( or zip ) file and creates a list of filenames
// and zip info structures
//
boolean OpenPK3(const char *filename) {
  char cFilename[WORK_LEN];
  char cName[WORK_LEN];
  char cWork[WORK_LEN];
  unz_file_info zInfo;
  unzFile *zFile = new unzFile(unzOpen(filename));
  if (zFile != NULL && *zFile != NULL) {
    g_zFiles.Add(zFile);
    int nStatus = unzGoToFirstFile(*zFile);
    while (nStatus == UNZ_OK) {
      cFilename[0] = '\0';
      unzGetCurrentFileInfo(*zFile, &zInfo, cFilename, WORK_LEN, NULL, 0, NULL,
                            0);
      strlwr(cFilename);
      __ConvertDOSToUnixName(cWork, cFilename);
      if (strstr(cWork, ".") != NULL) {
        PK3FileInfo *pInfo = new PK3FileInfo();
        pInfo->m_pName = __StrDup(cWork);
        pInfo->m_pBasePath = __StrDup(g_strBasePath);
        memcpy(&pInfo->m_zInfo, (unz_s *)*zFile, sizeof(unz_s));
        pInfo->m_lSize = zInfo.uncompressed_size;
        pInfo->m_zFile = *zFile;
        g_PK3Files.Add(pInfo);
      }
      char *p = strstr(cFilename, TEXTURE_PATH);
      if (p != NULL) {
        // FIXME: path differences per os ?
        // catch solo directory entry
        if (strlen(p) > strlen(TEXTURE_PATH) + 1) {
          // skip textures + path seperator
          p += strlen(TEXTURE_PATH) + 1;
          int nEnd = strcspn(p, PATH_SEPERATORS);
          strncpy(cName, p, nEnd);
          cName[nEnd] = '\0';

          boolean bFound = false;
          StrList *pl = g_PK3TexturePaths.Next();
          while (pl != NULL) {
            if (strcmpi(pl->Ref(), cName) == 0) {
              // already have this, continue
              bFound = true;
              break;
            }
            pl = pl->Next();
          }
          if (!bFound) {
            g_PK3TexturePaths.Add(new Str(cName));
          }
        }
      }
      nStatus = unzGoToNextFile(*zFile);
    }
  }
  return (zFile != NULL);
}

void closePK3(unzFile zf) { unzClose(zf); }

void SetPakExtension(const char *ext) {
  if (ext == NULL || ext[0] == '\0') {
    strcpy(g_pakExtPrimary, ".pk3");
    return;
  }
  char tmp[32];
  if (ext[0] == '.')
    snprintf(tmp, sizeof(tmp), "%s", ext);
  else
    snprintf(tmp, sizeof(tmp), ".%s", ext);
  for (char *p = tmp; *p; p++) {
    if (*p >= 'A' && *p <= 'Z')
      *p += 32;
  }
  strncpy(g_pakExtPrimary, tmp, sizeof(g_pakExtPrimary) - 1);
  g_pakExtPrimary[sizeof(g_pakExtPrimary) - 1] = '\0';
}

/*
Package-DIR extension derived from the primary package extension:
strip the leading dot, append "dir". ".pk3" -> ".pk3dir",
".dpk" -> ".dpkdir". Always includes the leading dot.
*/
void GetPakDirExtension(char *out, size_t cap) {
  const char *base = g_pakExtPrimary;
  if (base[0] == '.')
    base++;
  snprintf(out, cap, ".%sdir", base);
}

#ifndef _WIN32
static bool HasPakExtensionCI(const char *name, const char *ext) {
  size_t nlen = strlen(name), elen = strlen(ext);
  if (elen == 0 || nlen < elen)
    return false;
  const char *suf = name + nlen - elen;
  for (size_t i = 0; i < elen; i++) {
    char c = suf[i];
    if (c >= 'A' && c <= 'Z')
      c += 32;
    if (c != ext[i])
      return false;
  }
  return true;
}
#endif

void OpenPakFile(const char *filename) {
  int i;
  char *str1, *str2;
  DIRECTORY *dummy;

  if (!pakopen)
    paktextures = NULL;

  HavePakColormap = false;

  Str strTest(filename);
  strTest.MakeLower();
  if (strTest.Find("pk3") >= 0 || strTest.Find("zip") >= 0 || strTest.Find(g_pakExtPrimary + 1) >= 0) {
    pakopen = g_bPK3 = OpenPK3(filename);
    return;
  }

  if ((pakfile[m_nPAKIndex] = OpenFileReadMagic(filename, &f_type)) == NULL) {
    // FIXME: error routine
    // Sys_Printf("ERROR: Could not open %s", filename);
    return;
  }

  if (f_type != FTYPE_PACK) {
    // Sys_Printf("ERROR: %s is not a valid pack file", filename);
    if (f_type != FTYPE_ERROR)
      fclose(pakfile[m_nPAKIndex]);
    return;
  }
  pakdirptr = ReadPACKDirectory(pakfile[m_nPAKIndex], 0, &dirsize);
  if (pakdirptr == NULL) {
    // Sys_Printf("ERROR: Could not read pack directory", filename);
    fclose(pakfile[m_nPAKIndex]);
    return;
  }
  if (dirsize == 0) {
    fclose(pakfile[m_nPAKIndex]);
    return;
  }
  for (i = 0; i < dirsize; i++) {
    if (!strnicmp("textures/", pakdirptr[i].name, 9)) {
      dummy = paktextures;
      str1 = pakdirptr[i].name + 9;
      while (strchr(str1, '/')) {
        str2 = strchr(str1, '/');
        *str2++ = '\0';
        dummy = AddPakDir(dummy == paktextures ? &paktextures : &dummy, str1);
        str1 = str2;
      }

      AddToFileListAlphabetized(&(dummy->files), str1, pakdirptr[i].offset,
                                pakdirptr[i].size, true);
    } else if (!strnicmp("pics/colormap.pcx", pakdirptr[i].name, 17)) {
      HavePakColormap = true;
      PakColormapOffset = pakdirptr[i].offset;
      PakColormapSize = pakdirptr[i].size;
    }
  }
  pakopen = true;
}

void ClearPaKDir(DIRECTORY **dir) {
  DIRECTORY *d1 = *dir, *d2;

  while (d1) {
    ClearFileList(&(d1->files));
    d2 = d1;
    d1 = d1->next;
    free(d2);
  }
}

void CleanUpPakDirs() {
  ClearPaKDir(&paktextures);
  paktextures = NULL;
  dirhead = NULL;
  g_PK3TexturePaths.RemoveAll();
  g_PK3Files.RemoveAll();
}

void ClosePakFile(void) {
  if (pakopen) {
    if (g_bPK3) {
      ZFileList *p = g_zFiles.Next();
      while (p != NULL) {
        unzFile uz = p->Ref();
        closePK3(uz);
        p = p->Next();
      }
    } else {
      fclose(pakfile[m_nPAKIndex]);
    }
  }
  pakopen = false;
  CleanUpPakDirs();
}

/*
Suffix compare, case-insensitive. Used to keep "*.pk3dir" entries out of
the archive scan: Windows _findfirst matches "*.pk3" against the 8.3
short name of a ".pk3dir" directory (e.g. WFD M3~1.PK3), so the long
name must be filtered explicitly.
*/
static bool SuffixIsCI(const char *name, const char *suffix) {
  size_t nlen = strlen(name), slen = strlen(suffix);
  if (slen == 0 || nlen < slen)
    return false;
  const char *tail = name + nlen - slen;
  for (size_t i = 0; i < slen; i++) {
    char c = tail[i];
    if (c >= 'A' && c <= 'Z')
      c += 32;
    if (c != suffix[i])
      return false;
  }
  return true;
}

void InitPakFile(const char *pBasePath, const char *pName) {
  char normalizedBasePath[1024];
  strncpy(normalizedBasePath, pBasePath, sizeof(normalizedBasePath) - 1);
  normalizedBasePath[sizeof(normalizedBasePath) - 1] = '\0';

  // Normalize slashes to forward slashes for internal consistency
  for (int i = 0; normalizedBasePath[i]; i++) {
    if (normalizedBasePath[i] == '\\') normalizedBasePath[i] = '/';
  }

  strncpy(g_strBasePath, normalizedBasePath, sizeof(g_strBasePath) - 1);
  g_strBasePath[sizeof(g_strBasePath) - 1] = '\0';

  if (pName == NULL) {
    _printf("  Scanning for archives in: %s\n", normalizedBasePath);

#ifdef _WIN32
    char *pk3Files[1024];
    int numPk3s = 0;
    const char *scanExts[2] = { g_pakExtPrimary, ".pk3" };
    int numScanExts = (strcmp(g_pakExtPrimary, ".pk3") != 0) ? 2 : 1;
    char pakDirExt[32];
    GetPakDirExtension(pakDirExt, sizeof(pakDirExt));

    for (int pat = 0; pat < numScanExts; pat++) {
      Str strPath(normalizedBasePath);
      AddSlash(strPath);
      strPath += "*";
      strPath += scanExts[pat];

      // Create a working copy for _findfirst with backslashes
      char winPath[WORK_LEN];
      strncpy(winPath, strPath.GetBuffer(), sizeof(winPath) - 1);
      winPath[sizeof(winPath) - 1] = '\0';
      for (int i = 0; winPath[i]; i++) {
        if (winPath[i] == '/') winPath[i] = '\\';
      }

      struct _finddata_t fileinfo;
      intptr_t handle = _findfirst(winPath, &fileinfo);
      if (handle == -1)
        continue;
      do {
        if (SuffixIsCI(fileinfo.name, pakDirExt))
          continue; // pk3dir: not an archive (8.3 short names would match "*.pk3")
        if (numPk3s < 1024) {
          pk3Files[numPk3s] = (char *)malloc(strlen(fileinfo.name) + 1);
          strcpy(pk3Files[numPk3s], fileinfo.name);
          numPk3s++;
        }
      } while (_findnext(handle, &fileinfo) != -1);
      _findclose(handle);
    }

    if (numPk3s > 0) {

      // Sort alphabetically A to Z
      for (int i = 0; i < numPk3s - 1; i++) {
        for (int j = i + 1; j < numPk3s; j++) {
          if (Q_stricmp(pk3Files[i], pk3Files[j]) > 0) {
            char *temp = pk3Files[i];
            pk3Files[i] = pk3Files[j];
            pk3Files[j] = temp;
          }
        }
      }

      for (int i = 0; i < numPk3s; i++) {
        char cleanPath[WORK_LEN];
        sprintf(cleanPath, "%s/%s", normalizedBasePath, pk3Files[i]);
        _printf("    Found archive: %s\n", cleanPath);
        OpenPakFile(cleanPath);
        free(pk3Files[i]);
      }
    }
#else
    DIR *dir = opendir(normalizedBasePath);
    if (dir) {
      struct dirent *entry;
      char *pk3Files[1024];
      int numPk3s = 0;
      char pakDirExt[32];
      GetPakDirExtension(pakDirExt, sizeof(pakDirExt));
      while ((entry = readdir(dir)) != NULL) {
        if (SuffixIsCI(entry->d_name, pakDirExt))
          continue; // pk3dir: not an archive
        if (HasPakExtensionCI(entry->d_name, g_pakExtPrimary) || HasPakExtensionCI(entry->d_name, ".pk3")) {
          if (numPk3s < 1024) {
            pk3Files[numPk3s] = strdup(entry->d_name);
            numPk3s++;
          }
        }
      }
      closedir(dir);

      // Sort alphabetically A to Z
      for (int i = 0; i < numPk3s - 1; i++) {
        for (int j = i + 1; j < numPk3s; j++) {
          if (Q_stricmp(pk3Files[i], pk3Files[j]) > 0) {
            char *temp = pk3Files[i];
            pk3Files[i] = pk3Files[j];
            pk3Files[j] = temp;
          }
        }
      }

      for (int i = 0; i < numPk3s; i++) {
        char cleanPath[WORK_LEN];
        sprintf(cleanPath, "%s/%s", normalizedBasePath, pk3Files[i]);
        _printf("    Found archive: %s\n", cleanPath);
        OpenPakFile(cleanPath);
        free(pk3Files[i]);
      }
    }
#endif
  } else {
    OpenPakFile(pName);
  }
}


void ClearPakFiles(void) {
  ClosePakFile();
}

void ScanPakFiles(const char *basePath, void (*callback)(const char *filename)) {
  if (!g_bPK3)
    return;

  // Normalize incoming basePath for comparison
  char normPath[1024];
  strncpy(normPath, basePath, sizeof(normPath) - 1);
  normPath[sizeof(normPath) - 1] = '\0';
  for (int i = 0; normPath[i]; i++) {
    if (normPath[i] == '\\') normPath[i] = '/';
  }
  // Ensure trailing slash for robust comparison
  int len = strlen(normPath);
  if (len > 0 && normPath[len-1] != '/') {
      if (len < sizeof(normPath) - 1) {
          normPath[len] = '/';
          normPath[len+1] = '\0';
      }
  }

  PK3List *p = g_PK3Files.Next();
  while (p != NULL) {
    PK3FileInfo *pKey = p->Ptr();
    // If basePath is provided, skip entries from other base paths.
    // Normalize m_pBasePath the same way as normPath (slashes + trailing
    // slash): vfsPath[0] (pakpath root) is registered WITHOUT a trailing
    // slash, and a strict compare would reject every pak from that root,
    // silently excluding its shader files from the scan.
    if (basePath != NULL && pKey->m_pBasePath != NULL) {
      char normBase[1024];
      strncpy(normBase, pKey->m_pBasePath, sizeof(normBase) - 1);
      normBase[sizeof(normBase) - 1] = '\0';
      for (int i = 0; normBase[i]; i++) {
        if (normBase[i] == '\\') normBase[i] = '/';
      }
      int blen = strlen(normBase);
      if (blen > 0 && normBase[blen-1] != '/') {
          if (blen < sizeof(normBase) - 1) {
              normBase[blen] = '/';
              normBase[blen+1] = '\0';
          }
      }
      if (strcmpi(normBase, normPath) != 0) {
        p = p->Next();
        continue;
      }
    }
    callback(pKey->m_pName);
    p = p->Next();
  }
}
