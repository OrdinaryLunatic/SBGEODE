#include <dpmi/dpmi.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "utility.h"

// http://www.techhelpmanual.com/346-dos_environment.html
int DOS_OpenEnvironment(struct DOS_Environment *env)
{
    // Find COMMAND.COM. A damaged parent chain must not hang the client.
    DPMI_REG r = {0};
    r.h.ah = 0x62;
    if(DPMI_CallRealModeINT(0x21, &r) != 0 || (r.w.flags & CPU_CFLAG) || !r.w.bx) return -1;
    uint32_t parent = r.w.bx;
    for(unsigned depth = 0; ; ++depth)
    {
        if(!parent || depth == 256) return -1;
        env->psp = parent << 4;
        parent = DPMI_LoadW(env->psp + 0x16);
        if(parent == env->psp >> 4) break;
    }
    env->address = (uint32_t)DPMI_LoadW(env->psp + 0x2C) << 4;
    if(!env->address) return -1;
    env->size = (uint32_t)DPMI_LoadW(env->address - 13) << 4;
    if(!env->size || env->size > 0x10000) return -1;
    env->data = malloc(env->size);
    return env->data ? 0 : -1;
}

int DOS_EditEnvironment(struct DOS_Environment *env, const char *name, const char *value,
                        int rewrite, int publish)
{
    if(!name || !value || !*name || !*value) return -1;
    size_t namelen = strlen(name), vallen = strlen(value);
    // Re-read before publication to preserve other variables. Never write
    // through a stale segment or assume the block still has its old size.
    if(DPMI_LoadW(env->psp + 0x2C) != env->address >> 4 ||
       DPMI_LoadW(env->address - 13) != env->size >> 4) return -1;
    char *buf = env->data;
    DPMI_LMemcpy(DPMI_PTR2L(buf), env->address, env->size);

    // Count the old entry as available space. Keep the other variables and
    // the optional DOS program name following the double NUL intact.
    char *end = buf + env->size, *s = buf, *entry = NULL;
    size_t old = 0, needed = namelen + 1 + vallen + 1;
    while(s < end && *s)
    {
        char* nul = memchr(s, 0, end-s);
        if(!nul) return -1;
        if(nul-s > namelen && s[namelen] == '=' && !memicmp(s, name, namelen))
        {
            if(!rewrite || entry) return -1; // ambiguous duplicate
            entry = s;
            old = nul+1-s;
        }
        s = nul+1;
    }
    if(s == end) return -1;
    if(!entry) entry = s;
    char* tail = s + 1;
    if(s == buf)
    {
        if(*tail) return -1;
        ++tail;
        old = 1; // replace the first NUL in an empty environment
    }
    if(end-tail >= 2 && tail[0] == 1 && tail[1] == 0)
    {
        char* nul = memchr(tail+2, 0, end-tail-2);
        if(!nul) return -1;
        tail = nul+1;
    }
    if(needed > (size_t)(end-tail) + old) return -1;
    if(!publish) return 0;
    memmove(entry+needed, entry+old, tail-(entry+old));
    sprintf(entry, "%s=%s", name, value);
    DPMI_LMemcpy(env->address, DPMI_PTR2L(buf), env->size);
    return 0;
}

// Replace libc setenv so callers update COMMAND.COM, not just this process.
int setenv(const char *name, const char *value, int rewrite)
{
    struct DOS_Environment env;
    if(DOS_OpenEnvironment(&env)) return -1;
    int result = DOS_EditEnvironment(&env, name, value, rewrite, TRUE);
    free(env.data);
    return result;
}

#ifdef DJGPP
extern char **__crt0_argv;
#define __argv __crt0_argv
#endif

int get_program_path(char* buf, int size)
{
    int len = strlen(__argv[0]);
    len = min(len, size-1);

    memcpy(buf, __argv[0], len);
    buf[len] = '\0';
    //djgpp path uses /
    for(int i = 0; i < len; ++i)
    {
        if(buf[i] == '/') buf[i] = '\\';
    }

    int i = len;
    while(buf[i] != '\\' && i > 0) --i;

    if(buf[i] != '\\') //not full path?
        i = 0;

    buf[i] = '\0';
    return i;
}

char* get_abs_path(char* dest, int size, const char* path)
{
    if(!is_path_abs(path))
    {
        char p_path[_MAX_PATH];
        int p_path_len;
        p_path_len = get_program_path(p_path, sizeof(p_path));

        int len = strlen(path);
        if(p_path_len + 1 < sizeof(p_path)
            && p_path_len + len + 1 < size)
        {
            p_path[p_path_len++] = '\\';
            p_path[p_path_len] = '\0';

            memcpy(dest, p_path, p_path_len);
            memcpy(dest+p_path_len, path, len + 1);
            return dest;
        }
    }

    int len = min(strlen(path),size-1);
    memcpy(dest, path, len+1);
    dest[len] = '\0';
    return dest;
}

void* load_file(const char* file, uint32_t buff_offset, uint32_t* size)
{
    *size = 0;
    FILE* fp = fopen(file, "rb");
    if(!fp)
        return NULL;
    
    BOOL ok = FALSE;
    char* buf = NULL;
    do
    {
        if(fseek(fp, 0, SEEK_END))
            break;
        long p = ftell(fp);
        if(p == -1)
            break;
        *size = p;
        if(fseek(fp, 0, SEEK_SET))
            break;
        buf = (char*)malloc(p+buff_offset);
        if(!buf)
            break;

        if(fread(buf+buff_offset, p, 1, fp) != 1)
            break;
        ok = TRUE;
    } while(0);

    if(!ok)
    {
        *size = 0;
        free(buf);
        buf = NULL;
    }
    fclose(fp);
    return buf;
}
