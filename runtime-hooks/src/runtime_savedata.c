/* libSceSaveData on host directories:
 *   <user>/savedata/<user id>/<title id>/<dir name>/        files the game writes
 *   <user>/savedata/<user id>/<title id>/<dir name>.sce_sys/ param.bin, icon0.png
 *   <user>/savedata/<user id>/<title id>.memory/memory.dat  SaveDataMemory
 * A mounted directory appears to the guest as /savedata0../savedata15.
 * Metadata lives beside the directory so the guest's own files are untouched. */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
/* The save-data module is the one that decides whether a title ever leaves its
 * boot screen: without sceSaveDataMount2 returning a mount point, DIVA never
 * opens its save and stays on the splash forever.  It only needs POSIX calls
 * that mingw has under different names, so it builds on Windows too. */
#if !defined(_WIN32) || defined(__MINGW32__)
#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>
#ifndef _WIN32
#include <ftw.h>
#else
#include <direct.h>
#include <io.h>
#define mkdir(p,m) _mkdir(p)
#define rmdir(p)   _rmdir(p)
#define unlink(p)  _unlink(p)
#define fsync(fd)  _commit(fd)
#define ftruncate(fd,size) _chsize_s((fd),(long long)(size))
#endif

#define ERR_PARAMETER ((int32_t)0x809F0000)
#define ERR_NOT_INITIALIZED ((int32_t)0x809F0001)
#define ERR_BUSY ((int32_t)0x809F0003)
#define ERR_NOT_MOUNTED ((int32_t)0x809F0004)
#define ERR_EXISTS ((int32_t)0x809F0007)
#define ERR_NOT_FOUND ((int32_t)0x809F0008)
#define ERR_INTERNAL ((int32_t)0x809F000B)
#define ERR_MOUNT_FULL ((int32_t)0x809F000C)
#define ERR_BAD_MOUNTED ((int32_t)0x809F000D)
#define ERR_INVALID_USER ((int32_t)0x809F0011)
#define ERR_MEMORY_NOT_READY ((int32_t)0x809F0012)
#define MODE_RDONLY 1
#define MODE_CREATE 4
#define MODE_COPY_ICON 16
#define MODE_CREATE2 32
#define SLOTS 16

typedef struct { char data[10]; char pad[6]; } TitleId;
typedef struct { char data[32]; } DirName;
typedef struct { char data[16]; } MountPoint;
typedef struct {
    char title[128], subtitle[128], detail[1024];
    uint32_t user_param; int32_t pad;
    int64_t mtime;
    uint8_t reserved[32];
} Param;
typedef struct { int32_t user; int32_t pad; const TitleId *title; const DirName *dir; const void *fingerprint;
                 uint64_t blocks; uint32_t mode; uint8_t reserved[32]; } Mount1;
typedef struct { int32_t user; int32_t pad; const DirName *dir; uint64_t blocks; uint32_t mode;
                 uint8_t reserved[32]; int32_t pad2; } Mount2;
typedef struct { MountPoint point; uint64_t required_blocks; uint32_t unused, status; uint8_t reserved[28]; int32_t pad; } MountResult;
typedef struct { int32_t user; int32_t pad; const TitleId *title; const DirName *dir; uint32_t unused;
                 uint8_t reserved[32]; int32_t pad2; } Delete;
typedef struct { int32_t user; int32_t pad; const TitleId *title; const DirName *dir; uint32_t key, order;
                 uint8_t reserved[32]; } SearchCond;
typedef struct { uint64_t blocks, free_blocks; uint8_t reserved[32]; } SearchInfo;
typedef struct { uint32_t hits; int32_t pad; DirName *names; uint32_t names_capacity, set_count;
                 Param *params; SearchInfo *infos; uint8_t reserved[12]; int32_t pad2; } SearchResult;
typedef struct { const void *buffer; uint64_t buffer_size, data_size; uint8_t reserved[32]; } Icon;
typedef struct { int32_t user; int32_t pad; const TitleId *title; const DirName *dir;
                 Param *param; Icon *icon; uint8_t reserved[32]; } CheckBackup;
typedef struct { int32_t user; int32_t pad; const TitleId *title; const DirName *dir;
                 const void *fingerprint; uint32_t unused; uint8_t reserved[32]; int32_t pad2; } RestoreBackup;
typedef struct { int32_t user; int32_t pad; const TitleId *title; const DirName *dir;
                 const void *fingerprint; uint8_t reserved[32]; } TransferMount;
_Static_assert(sizeof(Param)==1328,"OrbisSaveDataParam layout");
_Static_assert(sizeof(Mount1)==80 && sizeof(Mount2)==64,"OrbisSaveDataMount layouts");
_Static_assert(sizeof(MountResult)==64,"OrbisSaveDataMountResult layout");
_Static_assert(sizeof(SearchCond)==64 && sizeof(SearchResult)==56,"dir name search layouts");

static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static int initialized;
static char title_id[16]="UNKNOWN";
static struct { int used; char host[700], meta[700]; } slots[SLOTS];
static char memory_path[720];
static uint64_t memory_size;
/* The save root: BB_SAVEDATA_DIR when set (a folder the player chose), else <user dir>/savedata. */
static const char *savedata_root(char *buf, size_t size) {
    const char *env=getenv("BB_SAVEDATA_DIR");
    if (env && env[0]) return env;
    snprintf(buf,size,"%s/savedata",runtime_file_user_dir());
    return buf;
}
static size_t mounts_done, memory_writes;

/* Bloodborne "sound hack" (rainvmaker, from the Diegolix29 shadPS4 fork): the game data
 * save carries a flag at 0x204E of userdata0010; with it clear, parts of the game's audio
 * (e.g. the player's weapon sounds) never play. It is set before the game reads the save.
 * BB_SOUND_HACK=0 leaves saves untouched. */
static void bloodborne_sound_hack(void) {
    static const char *const ids[]={"CUSA00207","CUSA00208","CUSA00299","CUSA00900","CUSA01363","CUSA03014","CUSA03023","CUSA03173","CUSA03179"};
    const char *env=getenv("BB_SOUND_HACK");
    if (env && env[0]=='0') return;
    int bloodborne=0;
    for (size_t i=0;i<sizeof(ids)/sizeof(*ids);++i) if (!strcmp(title_id,ids[i])) bloodborne=1;
    if (!bloodborne) return;
    char usersbuf[700];
    const char *users=savedata_root(usersbuf,sizeof(usersbuf));
    DIR *dir=opendir(users);
    if (!dir) return;
    for (struct dirent *e; (e=readdir(dir));) {
        if (e->d_name[0]=='.') continue;
        char path[1100];
        snprintf(path,sizeof(path),"%s/%s/%s/SPRJ0005/userdata0010",users,e->d_name,title_id);
        FILE *f=fopen(path,"r+b");
        if (!f) continue;
        int old=fseek(f,0x204E,SEEK_SET) ? EOF : fgetc(f);
        if (old!=EOF && old!=1 && !fseek(f,0x204E,SEEK_SET)) {
            fputc(1,f);
            printf("Runtime: Bloodborne sound flag set in %s (was %d)\n",path,old);
        }
        fclose(f);
    }
    closedir(dir);
}
void runtime_savedata_configure(const char *title) {
    if (title && *title) snprintf(title_id,sizeof(title_id),"%s",title);
    bloodborne_sound_hack();
}

static int make_dirs(const char *path) {
    char buffer[700];
    snprintf(buffer,sizeof(buffer),"%s",path);
    for (char *p=buffer+1;*p;++p) if (*p=='/') { *p=0; mkdir(buffer,0755); *p='/'; }
    return mkdir(buffer,0755) && errno!=EEXIST ? -1 : 0;
}
static void root(int32_t user, const char *title, char *out, size_t size) {
    char base[700];
    snprintf(out,size,"%s/%d/%s",savedata_root(base,sizeof(base)),user,title && *title ? title : title_id);
}
static int valid_name(const char *name, size_t max) {
    size_t n=strnlen(name,max);
    if (!n || n==max) return 0;
    for (size_t i=0;i<n;++i) if (name[i]=='/' || name[i]=='\\' || (name[i]=='.' && (i==0 || name[i-1]=='.'))) return 0;
    return 1;
}
/* shadPS4 accepts an EMPTY dirName in sceSaveDataMount2 (it is just used as the
 * sub-directory name; "" means mount the title's save root).  Games like DIVA
 * use an empty dirName for their single global save.  Delete/search keep the
 * strict valid_name above; only mount uses this relaxed check. */
static int valid_mount_name(const char *name, size_t max) {
    size_t n=strnlen(name,max);
    if (n==max) return 0;            /* unterminated */
    for (size_t i=0;i<n;++i) if (name[i]=='/' || name[i]=='\\' || (name[i]=='.' && (i==0 || name[i-1]=='.'))) return 0;
    return 1;                         /* n==0 (empty) is legal for mount */
}
/* A whole file replaced in one rename (a crash mid-write keeps the old one). */
static int write_atomic(const char *path, const void *data, size_t size) {
    char temp[760]; snprintf(temp,sizeof(temp),"%s.bbtmp",path);
    FILE *f=fopen(temp,"wb");
    if (!f) return -1;
    int ok=fwrite(data,1,size,f)==size && !fflush(f) && !fsync(fileno(f));
    ok=!fclose(f) && ok;
    if (!ok || rename(temp,path)) { unlink(temp); return -1; }
    return 0;
}
static void write_param(const char *meta, const Param *p) {
    char path[700]; snprintf(path,sizeof(path),"%s/param.bin",meta);
    Param copy=*p; copy.mtime=time(NULL);
    write_atomic(path,&copy,sizeof(copy));
}
static int read_param(const char *meta, Param *p) {
    char path[700]; snprintf(path,sizeof(path),"%s/param.bin",meta);
    memset(p,0,sizeof(*p));
    FILE *f=fopen(path,"rb");
    if (!f) return -1;
    size_t n=fread(p,sizeof(*p),1,f); fclose(f);
    struct stat st;
    if (!stat(path,&st)) p->mtime=st.st_mtime;
    return n==1 ? 0 : -1;
}
#ifndef _WIN32
static int remove_entry(const char *path, const struct stat *st, int flag, struct FTW *ftw) {
    (void)st; (void)flag; (void)ftw; return remove(path);
}
#else
/* mingw has no nftw(): walk the tree by hand, children first. */
static void rm_tree(const char *path) {
    struct stat st;
    if (stat(path,&st)) return;
    if (S_ISDIR(st.st_mode)) {
        DIR *d=opendir(path);
        if (d) {
            struct dirent *e;
            while ((e=readdir(d))) {
                if (!strcmp(e->d_name,".") || !strcmp(e->d_name,"..")) continue;
                char child[1100];
                snprintf(child,sizeof(child),"%s/%s",path,e->d_name);
                rm_tree(child);
            }
            closedir(d);
        }
        rmdir(path);
        return;
    }
    unlink(path);
}
#endif
static void remove_tree(const char *path) {
#ifdef _WIN32
    rm_tree(path);
#else
    nftw(path,remove_entry,16,FTW_DEPTH|FTW_PHYS);
#endif
}

/* Trace every sceSaveData* call with its return value so a failing load can be
 * attributed to the exact API/argument instead of guessing.  Cheap: only fires
 * on the handful of calls a title makes around a save dialog. */
static int32_t trace_ret(const char *api,int32_t r) {
    printf("Runtime: sceSaveData TRACE %-28s -> 0x%08x\n",api,(uint32_t)r);
    return r;
}
static ABI int32_t save_initialize(const void *param) { (void)param; initialized=1; return trace_ret("Initialize",0); }
static ABI int32_t save_terminate(void) {
    if (!initialized) return trace_ret("Terminate",ERR_NOT_INITIALIZED);
    initialized=0; return trace_ret("Terminate",0);
}
static int32_t mount(int32_t user, const char *title, const DirName *dir, uint32_t mode, MountResult *result) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (user<0) return ERR_INVALID_USER;
    if (!dir || !result || !valid_mount_name(dir->data,sizeof(dir->data))) {
        printf("Runtime: sceSaveData TRACE mount REJECT dir=%p result=%p name='%s' valid=%d\n",
               (void*)dir,(void*)result,dir?dir->data:"(null)",
               dir?(int)valid_mount_name(dir->data,sizeof(dir->data)):0);
        return ERR_PARAMETER;
    }
    char base[600], host[640], meta[680], pfile[720];
    root(user,title,base,sizeof(base));
    if (dir->data[0]) {
        snprintf(host,sizeof(host),"%s/%s",base,dir->data);
        snprintf(meta,sizeof(meta),"%s/%s.sce_sys",base,dir->data);
    } else {
        snprintf(host,sizeof(host),"%s",base);
        snprintf(meta,sizeof(meta),"%s/.sce_sys",base);
    }
    snprintf(pfile,sizeof(pfile),"%s/param.bin",meta);
    struct stat st;
    /* Match shadPS4 SaveInstance::Exists(): check metadata param file rather than S_ISDIR(host),
     * so an empty dirName ("") or an interrupted empty folder is not mistaken for an existing save. */
    int exists=!stat(pfile,&st) && S_ISREG(st.st_mode);
    if (!exists && dir->data[0] && !stat(host,&st) && S_ISDIR(st.st_mode)) {
        /* Compatibility with a pre-populated save folder that lacks param.bin but has save files. */
        DIR *hd=opendir(host);
        if (hd) {
            for (struct dirent *de; (de=readdir(hd));) {
                if (de->d_name[0]!='.') { exists=1; break; }
            }
            closedir(hd);
        }
    }
    printf("Runtime: sceSaveData TRACE mount dir='%s' mode=0x%x exists=%d base='%s'\n",
           dir->data,mode,exists,base);
    if ((mode & MODE_CREATE) && exists) return ERR_EXISTS;
    if (!(mode & (MODE_CREATE|MODE_CREATE2)) && !exists) return ERR_NOT_FOUND;
    pthread_mutex_lock(&lock);
    int slot=-1;
    for (int i=0;i<SLOTS;++i) {
        if (slots[i].used && !strcmp(slots[i].host,host)) { pthread_mutex_unlock(&lock); return ERR_BUSY; }
        if (!slots[i].used && slot<0) slot=i;
    }
    if (slot<0) { pthread_mutex_unlock(&lock); return ERR_MOUNT_FULL; }
    if ((make_dirs(host) || make_dirs(meta))) { pthread_mutex_unlock(&lock); return ERR_INTERNAL; }
    if (!exists) { Param empty={0}; write_param(meta,&empty); }
    slots[slot].used=1;
    snprintf(slots[slot].host,sizeof(slots[slot].host),"%s",host);
    snprintf(slots[slot].meta,sizeof(slots[slot].meta),"%s",meta);
    memset(result,0,sizeof(*result));
    char point[32];
    snprintf(point,sizeof(point),"/savedata%d",slot&15);
    memcpy(result->point.data,point,strlen(point)+1);
    result->status=exists ? 0 : 1; /* CREATED */
    runtime_file_mount(result->point.data,host);
    ++mounts_done;
    pthread_mutex_unlock(&lock);
    printf("Runtime: save data '%s' mounted at %s (%s%s)\n",dir->data,result->point.data,
           exists ? "existing" : "created",(mode & MODE_RDONLY) ? ", read-only" : "");
    return 0;
}
static ABI int32_t save_mount(const Mount1 *m, MountResult *result) {
    if (!m) return trace_ret("Mount",ERR_PARAMETER);
    printf("Runtime: sceSaveData TRACE Mount user=%d title='%s' dir='%s' mode=0x%x\n",
           m->user,m->title?m->title->data:"(null)",m->dir?m->dir->data:"(null)",m->mode);
    return trace_ret("Mount",mount(m->user,m->title ? m->title->data : NULL,m->dir,m->mode,result));
}
static ABI int32_t save_mount2(const Mount2 *m, MountResult *result) {
    if (!m) return trace_ret("Mount2",ERR_PARAMETER);
    printf("Runtime: sceSaveData TRACE Mount2 user=%d dir='%s' mode=0x%x\n",
           m->user,m->dir?m->dir->data:"(null)",m->mode);
    return trace_ret("Mount2",mount(m->user,NULL,m->dir,m->mode,result));
}
static int slot_of(const MountPoint *point) {
    if (!point || strncmp(point->data,"/savedata",9)) return -1;
    int slot=atoi(point->data+9);
    return slot>=0 && slot<SLOTS && slots[slot].used ? slot : -1;
}
static ABI int32_t save_umount(const MountPoint *point) {
    if (!initialized) return trace_ret("Umount",ERR_NOT_INITIALIZED);
    if (!point) return trace_ret("Umount",ERR_PARAMETER);
    pthread_mutex_lock(&lock);
    int slot=slot_of(point);
    if (slot>=0) {
        runtime_file_unmount(point->data);
        slots[slot].used=0;
    }
    pthread_mutex_unlock(&lock);
    if (slot>=0) runtime_songlimit_flush();
    return trace_ret("Umount",slot>=0 ? 0 : ERR_NOT_MOUNTED);
}
static ABI int32_t save_umount_backup(const MountPoint *point) {
    printf("Runtime: sceSaveData TRACE UmountWithBackup point='%s'\n",point ? point->data : "(null)");
    return save_umount(point);
}
static ABI int32_t save_check_backup(const CheckBackup *c) {
    if (!initialized) return trace_ret("CheckBackupData",ERR_NOT_INITIALIZED);
    if (!c || !c->dir) return trace_ret("CheckBackupData",ERR_PARAMETER);
    printf("Runtime: sceSaveData TRACE CheckBackupData user=%d dir='%s'\n",c->user,c->dir->data);
    return trace_ret("CheckBackupData",ERR_NOT_FOUND);
}
static ABI int32_t save_restore_backup(const RestoreBackup *r) {
    if (!initialized) return trace_ret("RestoreBackupData",ERR_NOT_INITIALIZED);
    if (!r || !r->dir) return trace_ret("RestoreBackupData",ERR_PARAMETER);
    printf("Runtime: sceSaveData TRACE RestoreBackupData user=%d dir='%s'\n",r->user,r->dir->data);
    return trace_ret("RestoreBackupData",ERR_NOT_FOUND);
}
static ABI int32_t save_transfer_mount(const TransferMount *m, MountResult *result) {
    if (!initialized) return trace_ret("TransferringMount",ERR_NOT_INITIALIZED);
    if (!m || !m->title || !m->dir || !result) return trace_ret("TransferringMount",ERR_PARAMETER);
    printf("Runtime: sceSaveData TRACE TransferringMount user=%d title='%s' dir='%s'\n",
           m->user,m->title->data,m->dir->data);
    return trace_ret("TransferringMount",mount(m->user,m->title->data,m->dir,MODE_RDONLY,result));
}
static ABI int32_t save_set_param(const MountPoint *point, uint32_t type, const void *buffer, uint64_t size) {
    if (!initialized) return trace_ret("SetParam",ERR_NOT_INITIALIZED);
    if (!buffer) return trace_ret("SetParam",ERR_PARAMETER);
    pthread_mutex_lock(&lock);
    int slot=slot_of(point);
    if (slot<0) { pthread_mutex_unlock(&lock); return trace_ret("SetParam",ERR_NOT_MOUNTED); }
    Param p; read_param(slots[slot].meta,&p);
    switch (type) {
    case 0: if (size<sizeof(Param)) goto bad; memcpy(&p,buffer,sizeof(p)); break;     /* ALL */
    case 1: snprintf(p.title,sizeof(p.title),"%.*s",(int)size,(const char *)buffer); break;
    case 2: snprintf(p.subtitle,sizeof(p.subtitle),"%.*s",(int)size,(const char *)buffer); break;
    case 3: snprintf(p.detail,sizeof(p.detail),"%.*s",(int)size,(const char *)buffer); break;
    case 4: if (size<4) goto bad; memcpy(&p.user_param,buffer,4); break;
    default: goto bad;
    }
    write_param(slots[slot].meta,&p);
    pthread_mutex_unlock(&lock);
    printf("Runtime: sceSaveData TRACE SetParam point='%s' type=%u size=%llu\n",point->data,type,(unsigned long long)size);
    return trace_ret("SetParam",0);
bad:
    pthread_mutex_unlock(&lock);
    return trace_ret("SetParam",ERR_PARAMETER);
}
static ABI int32_t save_icon(const MountPoint *point, const Icon *icon) {
    if (!initialized) return trace_ret("SaveIcon",ERR_NOT_INITIALIZED);
    if (!icon || !icon->buffer) return trace_ret("SaveIcon",ERR_PARAMETER);
    pthread_mutex_lock(&lock);
    int slot=slot_of(point);
    int32_t r=ERR_NOT_MOUNTED;
    if (slot>=0) {
        char path[700]; snprintf(path,sizeof(path),"%s/icon0.png",slots[slot].meta);
        r=write_atomic(path,icon->buffer,icon->data_size) ? ERR_INTERNAL : 0;
    }
    pthread_mutex_unlock(&lock);
    printf("Runtime: sceSaveData TRACE SaveIcon point='%s' size=%llu\n",point?point->data:"(null)",icon?(unsigned long long)icon->data_size:0ULL);
    return trace_ret("SaveIcon",r);
}
static ABI int32_t save_delete(const Delete *d) {
    if (!initialized) return trace_ret("Delete",ERR_NOT_INITIALIZED);
    if (!d || !d->dir || !valid_name(d->dir->data,sizeof(d->dir->data))) return trace_ret("Delete",ERR_PARAMETER);
    char base[600], host[640], meta[680];
    root(d->user,d->title ? d->title->data : NULL,base,sizeof(base));
    snprintf(host,sizeof(host),"%s/%s",base,d->dir->data);
    snprintf(meta,sizeof(meta),"%s/%s.sce_sys",base,d->dir->data);
    struct stat st;
    if (stat(host,&st)) return trace_ret("Delete",ERR_NOT_FOUND);
    remove_tree(host);
    remove_tree(meta);
    printf("Runtime: save data '%s' deleted\n",d->dir->data);
    return trace_ret("Delete",0);
}
/* SQL-LIKE pattern: % any run, _ one character. */
static int like(const char *s, const char *p) {
    if (!*p) return !*s;
    if (*p=='%') { for (;;++s) { if (like(s,p+1)) return 1; if (!*s) return 0; } }
    return *s && (*p=='_' || *p==*s) && like(s+1,p+1);
}
typedef struct { char name[32]; Param param; } Entry;
static uint32_t sort_key, sort_order;
static int compare(const void *a, const void *b) {
    const Entry *x=a, *y=b;
    int c = sort_key==1 ? (x->param.user_param>y->param.user_param)-(x->param.user_param<y->param.user_param)
          : sort_key==3 ? (x->param.mtime>y->param.mtime)-(x->param.mtime<y->param.mtime)
          : strcmp(x->name,y->name);
    return sort_order ? -c : c;
}
static ABI int32_t save_search(const SearchCond *cond, SearchResult *result) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!cond || !result) {
        printf("Runtime: sceSaveData TRACE DirNameSearch NULL cond=%p result=%p\n",(void*)cond,(void*)result);
        return ERR_PARAMETER;
    }
    char base[600];
    root(cond->user,cond->title ? cond->title->data : NULL,base,sizeof(base));
    Entry *entries=NULL; size_t count=0, capacity=0;
    DIR *d=opendir(base);
    for (struct dirent *e; d && (e=readdir(d));) {
        size_t n=strlen(e->d_name);
        if (e->d_name[0]=='.' || n>=32 || (n>8 && !strcmp(e->d_name+n-8,".sce_sys"))) continue;
        if (cond->dir && cond->dir->data[0] && !like(e->d_name,cond->dir->data)) continue;
        if (count==capacity) { capacity=capacity ? capacity*2 : 16; entries=realloc(entries,capacity*sizeof(*entries)); }
        snprintf(entries[count].name,32,"%s",e->d_name);
        char meta[680]; snprintf(meta,sizeof(meta),"%s/%s.sce_sys",base,e->d_name);
        read_param(meta,&entries[count].param);
        ++count;
    }
    if (d) closedir(d);
    sort_key=cond->key; sort_order=cond->order;
    if (count) qsort(entries,count,sizeof(*entries),compare);
    result->hits=(uint32_t)count;
    uint32_t set=count<result->names_capacity ? (uint32_t)count : result->names_capacity;
    for (uint32_t i=0;i<set;++i) {
        if (result->names) memcpy(result->names[i].data,entries[i].name,32);
        if (result->params) result->params[i]=entries[i].param;
        if (result->infos) { memset(&result->infos[i],0,sizeof(SearchInfo)); result->infos[i].blocks=32768; result->infos[i].free_blocks=16384; }
    }
    result->set_count=set;
    free(entries);
    printf("Runtime: sceSaveData TRACE DirNameSearch user=%d pattern='%s' -> hits=%u set=%u\n",
           cond->user, (cond->dir && cond->dir->data[0]) ? cond->dir->data : "*", result->hits, set);
    return trace_ret("DirNameSearch",0);
}
/* SaveDataMemory: one fixed-size blob per user/title. */
static ABI int32_t memory_setup(int32_t user, uint64_t size, const Param *param) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!size) {
        printf("Runtime: sceSaveData TRACE SetupSaveDataMemory size=0 (PARAMETER)\n");
        return ERR_PARAMETER;
    }
    char base[600], dir[640];
    root(user,NULL,base,sizeof(base));
    snprintf(dir,sizeof(dir),"%s.memory",base);
    if (make_dirs(dir)) return ERR_INTERNAL;
    pthread_mutex_lock(&lock);
    snprintf(memory_path,sizeof(memory_path),"%s/memory.dat",dir);
    FILE *f=fopen(memory_path,"r+b");
    if (!f) f=fopen(memory_path,"w+b");
    int32_t r=ERR_INTERNAL;
    if (f) {
        fseek(f,0,SEEK_END);
        if ((uint64_t)ftell(f)<size && ftruncate(fileno(f),(off_t)size)) goto done;
        memory_size=size; r=0;
    done:
        fclose(f);
    }
    if (!r && param) write_param(dir,param);
    pthread_mutex_unlock(&lock);
    if (!r) printf("Runtime: save data memory ready (%llu bytes)\n",(unsigned long long)size);
    return r;
}
static int32_t memory_io(void *buffer, uint64_t size, int64_t offset, int write) {
    if (!initialized) return ERR_NOT_INITIALIZED;
    if (!buffer || offset<0) return ERR_PARAMETER;
    pthread_mutex_lock(&lock);
    if (!memory_size) { pthread_mutex_unlock(&lock); return ERR_MEMORY_NOT_READY; }
    if ((uint64_t)offset+size>memory_size) { pthread_mutex_unlock(&lock); return ERR_PARAMETER; }
    FILE *f=fopen(memory_path,"r+b");
    int32_t r=ERR_INTERNAL;
    void *guard=write ? NULL : runtime_memory_io_begin((uintptr_t)buffer,size); /* the kernel reads into guest memory */
    if (f && !fseek(f,offset,SEEK_SET) &&
        (write ? fwrite(buffer,1,size,f) : fread(buffer,1,size,f))==size) r=0;
    runtime_memory_io_end(guard);
    if (f) fclose(f);
    if (!r && write) ++memory_writes;
    pthread_mutex_unlock(&lock);
    return r;
}
static ABI int32_t memory_get(int32_t user, void *buffer, uint64_t size, int64_t offset) { (void)user; return memory_io(buffer,size,offset,0); }
static ABI int32_t memory_set(int32_t user, void *buffer, uint64_t size, int64_t offset) { (void)user; return memory_io(buffer,size,offset,1); }
/* Asynchronous save events (backup/restore) are never generated offline.  The game
 * polls this after a mount; report "no event pending" (shadPS4: Error::NOT_FOUND). */
static ABI int32_t save_get_event_result(const void *param, void *event) {
    (void)param; (void)event; return ERR_NOT_FOUND; /* 0x809F0008 */
}

static const RuntimeExport exports[]={
    {"sceSaveDataInitialize",save_initialize}, {"sceSaveDataInitialize2",save_initialize},
    {"sceSaveDataInitialize3",save_initialize}, {"sceSaveDataTerminate",save_terminate},
    {"sceSaveDataMount",save_mount}, {"sceSaveDataMount2",save_mount2},
    {"sceSaveDataTransferringMount",save_transfer_mount},
    {"sceSaveDataUmount",save_umount}, {"sceSaveDataUmountWithBackup",save_umount_backup},
    {"sceSaveDataCheckBackupData",save_check_backup}, {"sceSaveDataRestoreBackupData",save_restore_backup},
    {"sceSaveDataSetParam",save_set_param}, {"sceSaveDataSaveIcon",save_icon}, {"sceSaveDataDelete",save_delete},
    {"sceSaveDataDirNameSearch",save_search},
    {"sceSaveDataSetupSaveDataMemory",memory_setup}, {"sceSaveDataGetSaveDataMemory",memory_get},
    {"sceSaveDataSetSaveDataMemory",memory_set},
    {"sceSaveDataGetEventResult",save_get_event_result},
};
uintptr_t runtime_savedata_resolve(const char *name) { return RUNTIME_LOOKUP(exports,name); }
void runtime_savedata_report(void) { runtime_songlimit_flush(); printf("Runtime: save data mounts=%zu, memory writes=%zu\n",mounts_done,memory_writes); }
#else
void runtime_savedata_configure(const char *title) { (void)title; }
uintptr_t runtime_savedata_resolve(const char *name) { (void)name; return 0; }
void runtime_savedata_report(void) {}
#endif
