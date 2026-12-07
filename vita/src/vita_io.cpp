// 64-bit file streams for the Vita.
//
// newlib's off_t is 32 bits on the Vita, and SDL3 reads files through
// fseeko()/ftello(), so a stream cannot seek or size past 2 GB.  The game's
// IMG_BD.BIN is about 2.7 GB (and a disc image larger still), so every
// SDL_IOFromFile() in ReiPan is redirected here (vita_prefix.h) to a stream
// built on sceIo, whose offsets are 64-bit.

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/io/dirent.h>

#include <SDL3/SDL_filesystem.h>

#include <SDL3/SDL_iostream.h>
#include <SDL3/SDL_stdinc.h>

#include <cstring>
#include <string>

namespace
{
struct VitaStream
{
    SceUID fd;
};

Sint64 SDLCALL StreamSize(void *userdata)
{
    SceIoStat st;
    if (sceIoGetstatByFd(static_cast<VitaStream *>(userdata)->fd, &st) < 0)
    {
        return -1;
    }
    return (Sint64)st.st_size;
}

Sint64 SDLCALL StreamSeek(void *userdata, Sint64 offset, SDL_IOWhence whence)
{
    int how = SCE_SEEK_SET;
    if (whence == SDL_IO_SEEK_CUR)
    {
        how = SCE_SEEK_CUR;
    }
    else if (whence == SDL_IO_SEEK_END)
    {
        how = SCE_SEEK_END;
    }
    const SceOff pos = sceIoLseek(static_cast<VitaStream *>(userdata)->fd, (SceOff)offset, how);
    return pos < 0 ? -1 : (Sint64)pos;
}

size_t SDLCALL StreamRead(void *userdata, void *ptr, size_t size, SDL_IOStatus *status)
{
    size_t total = 0;
    while (total < size)
    {
        // sceIoRead takes an int-sized count; read big requests in pieces.
        const size_t chunk = SDL_min(size - total, (size_t)(64u * 1024u * 1024u));
        const int got = sceIoRead(static_cast<VitaStream *>(userdata)->fd,
                                  static_cast<char *>(ptr) + total, (SceSize)chunk);
        if (got < 0)
        {
            *status = SDL_IO_STATUS_ERROR;
            return total;
        }
        if (got == 0)
        {
            *status = SDL_IO_STATUS_EOF;
            return total;
        }
        total += (size_t)got;
    }
    return total;
}

size_t SDLCALL StreamWrite(void *userdata, const void *ptr, size_t size, SDL_IOStatus *status)
{
    const int put = sceIoWrite(static_cast<VitaStream *>(userdata)->fd, ptr, (SceSize)size);
    if (put < 0)
    {
        *status = SDL_IO_STATUS_ERROR;
        return 0;
    }
    return (size_t)put;
}

bool SDLCALL StreamFlush(void *, SDL_IOStatus *)
{
    return true;
}

bool SDLCALL StreamClose(void *userdata)
{
    VitaStream *stream = static_cast<VitaStream *>(userdata);
    const bool ok = sceIoClose(stream->fd) >= 0;
    SDL_free(stream);
    return ok;
}

int OpenFlags(const char *mode)
{
    const bool plus = std::strchr(mode, '+') != nullptr;
    switch (mode[0])
    {
    case 'r':
        return plus ? SCE_O_RDWR : SCE_O_RDONLY;
    case 'w':
        return (plus ? SCE_O_RDWR : SCE_O_WRONLY) | SCE_O_CREAT | SCE_O_TRUNC;
    case 'a':
        return (plus ? SCE_O_RDWR : SCE_O_WRONLY) | SCE_O_CREAT | SCE_O_APPEND;
    default:
        return -1;
    }
}
}  // namespace

// Declared by <SDL3/SDL_iostream.h> under this name: vita_prefix.h renames
// SDL_IOFromFile before the header is read.
SDL_IOStream *VitaIOFromFile(const char *file, const char *mode)
{
    if (file == nullptr || mode == nullptr)
    {
        SDL_SetError("VitaIOFromFile: no path or mode");
        return nullptr;
    }
    const int flags = OpenFlags(mode);
    if (flags < 0)
    {
        SDL_SetError("VitaIOFromFile: bad mode '%s'", mode);
        return nullptr;
    }
    const SceUID fd = sceIoOpen(file, flags, 0777);
    if (fd < 0)
    {
        SDL_SetError("Couldn't open %s (0x%08x)", file, (unsigned)fd);
        return nullptr;
    }

    VitaStream *stream = static_cast<VitaStream *>(SDL_malloc(sizeof(VitaStream)));
    if (stream == nullptr)
    {
        sceIoClose(fd);
        return nullptr;
    }
    stream->fd = fd;

    SDL_IOStreamInterface iface;
    SDL_INIT_INTERFACE(&iface);
    iface.size = StreamSize;
    iface.seek = StreamSeek;
    iface.read = StreamRead;
    iface.write = StreamWrite;
    iface.flush = StreamFlush;
    iface.close = StreamClose;

    SDL_IOStream *io = SDL_OpenIO(&iface, stream);
    if (io == nullptr)
    {
        sceIoClose(fd);
        SDL_free(stream);
    }
    return io;
}

namespace
{
// sceIo wants no trailing slash on a directory, except right after "ux0:".
std::string Trimmed(const char *path)
{
    std::string p(path);
    while (p.size() > 1 && (p.back() == '/' || p.back() == '\\') && p[p.size() - 2] != ':')
    {
        p.pop_back();
    }
    return p;
}
}  // namespace

// Declared by <SDL3/SDL_filesystem.h> under these names (vita_prefix.h).
bool VitaGetPathInfo(const char *path, SDL_PathInfo *info)
{
    if (path == nullptr)
    {
        return SDL_SetError("VitaGetPathInfo: no path");
    }
    SceIoStat st;
    std::memset(&st, 0, sizeof(st));
    const int rc = sceIoGetstat(Trimmed(path).c_str(), &st);
    if (rc < 0)
    {
        return SDL_SetError("Can't stat %s (0x%08x)", path, (unsigned)rc);
    }
    if (info != nullptr)
    {
        SDL_zerop(info);
        info->type = SCE_S_ISDIR(st.st_mode)   ? SDL_PATHTYPE_DIRECTORY
                     : SCE_S_ISREG(st.st_mode) ? SDL_PATHTYPE_FILE
                                               : SDL_PATHTYPE_OTHER;
        info->size = info->type == SDL_PATHTYPE_FILE ? (Uint64)st.st_size : 0;
    }
    return true;
}

bool VitaEnumerateDirectory(const char *path, SDL_EnumerateDirectoryCallback callback,
                            void *userdata)
{
    if (path == nullptr || callback == nullptr)
    {
        return SDL_SetError("VitaEnumerateDirectory: no path or callback");
    }
    const std::string dir = Trimmed(path);
    const SceUID fd = sceIoDopen(dir.c_str());
    if (fd < 0)
    {
        return SDL_SetError("Can't open directory %s (0x%08x)", path, (unsigned)fd);
    }
    // The callback gets the folder with a trailing separator, as SDL's does.
    const std::string dirname = (dir.back() == '/' || dir.back() == ':') ? dir : dir + "/";
    SDL_EnumerationResult result = SDL_ENUM_CONTINUE;
    SceIoDirent ent;
    std::memset(&ent, 0, sizeof(ent));
    while (result == SDL_ENUM_CONTINUE && sceIoDread(fd, &ent) > 0)
    {
        if (std::strcmp(ent.d_name, ".") != 0 && std::strcmp(ent.d_name, "..") != 0)
        {
            result = callback(userdata, dirname.c_str(), ent.d_name);
        }
        std::memset(&ent, 0, sizeof(ent));
    }
    sceIoDclose(fd);
    return result != SDL_ENUM_FAILURE;
}
