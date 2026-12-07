#define ENABLE_DIF_REGISTRATIONS    ON
#include "dmvfs.h"
#include "dmlist.h"
#include <stdint.h>
#include <string.h>
#include <stdbool.h>
#include <errno.h>

/**
 * @brief File system interface functions cached per mount point (see get_fs_function)
 */
typedef enum {
    FS_OP_FOPEN,
    FS_OP_FCLOSE,
    FS_OP_FREAD,
    FS_OP_FWRITE,
    FS_OP_LSEEK,
    FS_OP_TELL,
    FS_OP_EOF,
    FS_OP_FFLUSH,
    FS_OP_ERROR,
    FS_OP_IOCTL,
    FS_OP_SYNC,
    FS_OP_GETC,
    FS_OP_PUTC,
    FS_OP_STAT,
    FS_OP_STATFS,
    FS_OP_CHMOD,
    FS_OP_UTIME,
    FS_OP_UNLINK,
    FS_OP_RENAME,
    FS_OP_MKDIR,
    FS_OP_DIREXISTS,
    FS_OP_OPENDIR,
    FS_OP_READDIR,
    FS_OP_CLOSEDIR,
    FS_OP_DEINIT,

    FS_OP_COUNT
} fs_op_t;

/**
 * @brief Cache of the file system module's DIF functions
 *
 * Resolving a DIF function (Dmod_GetDifFunction) compares the signatures of
 * the module's inputs one by one - thousands of instructions per lookup, paid
 * on every getc/fread/... call. The cache keeps each function once it has
 * been resolved, and the module identity it was resolved from, so a cached
 * pointer is never called once the module is gone (see is_fs_module_alive).
 */
typedef struct {
    const char* fs_identity;            /**< Dmod_GetName() of the module when the cache was created */
    void* functions[FS_OP_COUNT];       /**< Resolved functions, NULL until first used */
} fs_cache_t;

typedef struct {
    Dmod_Context_t* fs_context;
    char* mount_point;
    dmfsi_context_t mount_context;
    fs_cache_t* fs_cache;      /**< Cached DIF functions of fs_context (see get_fs_function) */
    volatile int ref_count;    /**< In-flight operations referencing this mount point (see mount_point_acquire/release) */
    bool reserved;             /**< Being mounted or unmounted: not free, not visible yet/anymore (see add_mount_point) */
} mount_point_t;

/**
 * @brief Value of file_t::magic while the handle is open (see file_is_valid)
 */
static const uint32_t FILE_MAGIC = 0x46494C45u;     /* 'FILE' */

typedef struct {
    uint32_t magic;            /**< FILE_MAGIC while open, cleared before the handle is freed - tells a stale handle from a live one */
    mount_point_t* mount_point;
    void* fs_file;
    int pid;
    volatile int busy_count;   /**< In-flight operations using this file handle (see file_acquire/release) */
} file_t;

/**
 * @brief Directory handle wrapper to inject mount points
 */
typedef struct {
    mount_point_t* mount_point;    // Mount point for the directory
    void* fs_dir;                  // Underlying filesystem directory handle
    char* abs_path;                // Absolute path of the directory being listed
    bool fs_exhausted;             // True when underlying FS has no more entries
    int mount_point_index;         // Current index in mount point injection (-1 = not started)
    int pid;                       // Process ID
} dir_handle_t;

static mount_point_t* g_mount_points = NULL;
static int g_max_mount_points = 0;
static int g_max_open_files = 0;
static void* g_mutex = NULL;
static void* g_load_mutex = NULL;   /* Serializes loading of file system modules - see load_lock() */
static void* g_listener_mutex = NULL;   /* Serializes the mount reports (dmfsi's _mount_changed dif) - see listener_lock() */
static void* g_mount_mutex = NULL;  /* Serializes mounts and unmounts - see mount_lock() */
static char* g_cwd = NULL;
static char* g_pwd = NULL;
static dmlist_context_t* g_open_files = NULL;   /* Open files (file_t*), one allocation each, at most g_max_open_files */

static const char* const* const g_fs_op_signatures[FS_OP_COUNT] = {
    [FS_OP_FOPEN]     = &dmod_dmfsi_fopen_sig,
    [FS_OP_FCLOSE]    = &dmod_dmfsi_fclose_sig,
    [FS_OP_FREAD]     = &dmod_dmfsi_fread_sig,
    [FS_OP_FWRITE]    = &dmod_dmfsi_fwrite_sig,
    [FS_OP_LSEEK]     = &dmod_dmfsi_lseek_sig,
    [FS_OP_TELL]      = &dmod_dmfsi_tell_sig,
    [FS_OP_EOF]       = &dmod_dmfsi_eof_sig,
    [FS_OP_FFLUSH]    = &dmod_dmfsi_fflush_sig,
    [FS_OP_ERROR]     = &dmod_dmfsi_error_sig,
    [FS_OP_IOCTL]     = &dmod_dmfsi_ioctl_sig,
    [FS_OP_SYNC]      = &dmod_dmfsi_sync_sig,
    [FS_OP_GETC]      = &dmod_dmfsi_getc_sig,
    [FS_OP_PUTC]      = &dmod_dmfsi_putc_sig,
    [FS_OP_STAT]      = &dmod_dmfsi_stat_sig,
    [FS_OP_STATFS]    = &dmod_dmfsi_statfs_sig,
    [FS_OP_CHMOD]     = &dmod_dmfsi_chmod_sig,
    [FS_OP_UTIME]     = &dmod_dmfsi_utime_sig,
    [FS_OP_UNLINK]    = &dmod_dmfsi_unlink_sig,
    [FS_OP_RENAME]    = &dmod_dmfsi_rename_sig,
    [FS_OP_MKDIR]     = &dmod_dmfsi_mkdir_sig,
    [FS_OP_DIREXISTS] = &dmod_dmfsi_direxists_sig,
    [FS_OP_OPENDIR]   = &dmod_dmfsi_opendir_sig,
    [FS_OP_READDIR]   = &dmod_dmfsi_readdir_sig,
    [FS_OP_CLOSEDIR]  = &dmod_dmfsi_closedir_sig,
    [FS_OP_DEINIT]    = &dmod_dmfsi_deinit_sig,
};

/**
 * @brief Check if DMVFS is initialized
 * @return true if initialized, false otherwise
 */
static inline bool is_initialized(void)
{
    return (g_mount_points != NULL);
}

/**
 * @brief Lock the DMVFS mutex
 * @return true on success, false on failure
 */
static inline bool lock_mutex(void)
{
    if(g_mutex == NULL)
    {
        dmvfs_reinit_mutex();
    }
    if(g_mutex != NULL)
    {
        int ret = Dmod_Mutex_Lock(g_mutex);
        if (ret == 0)
        {
            return true;
        }
        else if (ret == -ENOTSUP)
        {
            /* RTOS has not started yet - fall back to critical sections */
            Dmod_EnterCritical();
            return true;
        }
        return false;
    }
    else 
    {
        Dmod_EnterCritical();
    }
    return true;
}

/**
 * @brief Unlock the DMVFS mutex
 */
static inline void unlock_mutex(void)
{
    if(g_mutex != NULL)
    {
        int ret = Dmod_Mutex_Unlock(g_mutex);
        if (ret == -ENOTSUP)
        {
            /* RTOS has not started yet - we used critical sections for locking */
            Dmod_ExitCritical();
        }
    }
    else
    {
        Dmod_ExitCritical();
    }
}

/*
 * Loading a file system module is NOT done under g_mutex. Finding a module searches the file
 * systems (DMOD_REPO_PATHS, e.g. /mnt/<label>/bin on an SD card), which calls back into dmvfs and into the
 * driver of every volume on the way. A driver that is busy in another thread - FatFs holds its volume
 * mutex while it reads sectors through dmvfs, which needs g_mutex - then deadlocks with the thread that
 * holds g_mutex and waits for that volume. This lock only keeps two mounts from loading the same
 * module twice; nothing that holds it ever takes g_mutex while a driver call is pending.
 */
static void load_lock(void)
{
    if(g_load_mutex == NULL)
    {
        g_load_mutex = Dmod_Mutex_New(true);
    }
    if(g_load_mutex != NULL)
    {
        (void)Dmod_Mutex_Lock(g_load_mutex);    /* -ENOTSUP before the RTOS runs: nothing to wait for */
    }
}

static void load_unlock(void)
{
    if(g_load_mutex != NULL)
    {
        (void)Dmod_Mutex_Unlock(g_load_mutex);
    }
}

/*
 * The modules implementing dmfsi's _mount_changed dif are called with this lock held and g_mutex
 * released: they read files (a configuration directory on the new mount) and may mount or unmount themselves,
 * both of which need g_mutex. Recursive, so a mount made from a report is reported in the same thread.
 */
static void listener_lock(void)
{
    if(g_listener_mutex == NULL)
    {
        g_listener_mutex = Dmod_Mutex_New(true);
    }
    if(g_listener_mutex != NULL)
    {
        (void)Dmod_Mutex_Lock(g_listener_mutex);    /* -ENOTSUP before the RTOS runs: nothing to wait for */
    }
}

static void listener_unlock(void)
{
    if(g_listener_mutex != NULL)
    {
        (void)Dmod_Mutex_Unlock(g_listener_mutex);
    }
}

/**
 * @brief Tell every module implementing dmfsi's _mount_changed dif that a file system was mounted or is about to be
 *        unmounted (see dmfsi.h)
 *
 * Only enabled modules are found: a module that was unloaded or crashed out is not called.
 *
 * @note Must be called without g_mutex held - see listener_lock().
 */
static void notify_mount_listeners(const char* mount_point, bool mounted)
{
    listener_lock();
    Dmod_Context_t* module = NULL;
    while((module = Dmod_GetNextDifModule(dmod_dmfsi_mount_changed_sig, module)) != NULL)
    {
        dmod_dmfsi_mount_changed_t mount_changed =
            (dmod_dmfsi_mount_changed_t)Dmod_GetDifFunction(module, dmod_dmfsi_mount_changed_sig);
        if(mount_changed != NULL)
        {
            mount_changed(mount_point, mounted);
        }
    }
    listener_unlock();
}

/*
 * Mounts and unmounts run one at a time, but not under g_mutex (see add_mount_point()): two mounts of the same
 * device - the "ext" unit mounting the external flash at /ext and automount probing the same node - must not
 * initialize the file system at once, or both may fail. File operations do not take this lock, so a driver that
 * needs dmvfs while a file system is being initialized on its device still gets through. Recursive: a mount made
 * by a file system's init (or a mount report) in the same thread does not wait for itself.
 */
static void mount_lock(void)
{
    if(g_mount_mutex == NULL)
    {
        g_mount_mutex = Dmod_Mutex_New(true);
    }
    if(g_mount_mutex != NULL)
    {
        (void)Dmod_Mutex_Lock(g_mount_mutex);    /* -ENOTSUP before the RTOS runs: nothing to wait for */
    }
}

static void mount_unlock(void)
{
    if(g_mount_mutex != NULL)
    {
        (void)Dmod_Mutex_Unlock(g_mount_mutex);
    }
}

/**
 * @brief Mark a mount point as referenced by an in-flight operation
 *
 * Must be called while g_mutex is held (right after resolving the mount
 * point and before releasing the lock to call into the underlying
 * filesystem driver). Pairs with mount_point_release().
 *
 * This keeps the mount point alive/stable across a driver call that runs
 * without g_mutex held: _unmount_fs() refuses to tear a mount point down
 * while its ref_count is non-zero.
 */
static inline void mount_point_acquire(mount_point_t* mp)
{
    mp->ref_count++;
}

/**
 * @brief Release a reference taken with mount_point_acquire()
 *
 * Locks g_mutex internally - call this standalone, after the (unlocked)
 * driver call has returned.
 */
static inline void mount_point_release(mount_point_t* mp)
{
    lock_mutex();
    if (mp->ref_count > 0)
    {
        mp->ref_count--;
    }
    unlock_mutex();
}

/**
 * @brief Check that the file system module of a mount point is still loaded
 *
 * The module may have been unloaded (forcibly, or after a crash of the module)
 * since its functions were cached. Dmod_IsEnabled/Dmod_IsRunning verify the
 * context signature (cleared when the context is deleted), and the module name
 * pointer - which points into the loaded module image - tells a context reused
 * by another loaded module apart from the one the cache was created for.
 *
 * @param mp Mount point entry
 * @return true if the cached functions of the mount point can be called
 */
static bool is_fs_module_alive(const mount_point_t* mp)
{
    if(!Dmod_IsEnabled(mp->fs_context) && !Dmod_IsRunning(mp->fs_context))
    {
        return false;
    }
    return Dmod_GetName(mp->fs_context) == mp->fs_cache->fs_identity;
}

/**
 * @brief Get a DIF function of the file system module of a mount point
 *
 * The function is resolved once per mount point and cached, but every call
 * first checks that the module is still loaded (see is_fs_module_alive).
 *
 * @param mp Mount point entry
 * @param op File system operation
 * @return Function pointer, or NULL if the module is gone or does not implement it
 */
static void* get_fs_function(mount_point_t* mp, fs_op_t op)
{
    if(mp == NULL || mp->fs_cache == NULL || op >= FS_OP_COUNT)
    {
        return NULL;
    }

    if(!is_fs_module_alive(mp))
    {
        DMOD_LOG_ERROR("File system module of mount point '%s' is no longer loaded\n", mp->mount_point);
        return NULL;
    }

    if(mp->fs_cache->functions[op] == NULL)
    {
        mp->fs_cache->functions[op] = Dmod_GetDifFunction(mp->fs_context, *g_fs_op_signatures[op]);
    }
    return mp->fs_cache->functions[op];
}

/**
 * @brief Create the DIF function cache of a mount point
 *
 * @param fs_context File system module context
 * @return New cache, or NULL on allocation failure
 */
static fs_cache_t* create_fs_cache(Dmod_Context_t* fs_context)
{
    fs_cache_t* cache = (fs_cache_t*)Dmod_Malloc(sizeof(fs_cache_t));
    if(cache == NULL)
    {
        return NULL;
    }
    memset(cache, 0, sizeof(fs_cache_t));
    cache->fs_identity = Dmod_GetName(fs_context);
    return cache;
}

/**
 * @brief Mark a file handle as in-use by an in-flight operation
 *
 * Must be called while g_mutex is held. Pairs with file_release().
 * _fclose() refuses to close a file handle while its busy_count is
 * non-zero, which prevents another task's read/write from being left
 * holding a freed/reused file_t slot.
 */
static inline void file_acquire(file_t* file_entry)
{
    file_entry->busy_count++;
}

/**
 * @brief Release a reference taken with file_acquire()
 *
 * Locks g_mutex internally - call this standalone, after the (unlocked)
 * driver call has returned.
 */
static inline void file_release(file_t* file_entry)
{
    lock_mutex();
    if (file_entry->busy_count > 0)
    {
        file_entry->busy_count--;
    }
    unlock_mutex();
}

/**
 * @brief Duplicate a string
 * @param str String to duplicate
 * @return Pointer to duplicated string, or NULL on failure
 */
static char* duplicate_string(const char* str)
{
    if(str == NULL)
    {
        return NULL;
    }

    char* dup = Dmod_Malloc(strlen(str) + 1);
    if(dup != NULL)
    {
        strcpy(dup, str);
    }
    return dup;
}

/**
 * @brief Update a string (free old and duplicate new)
 * @param old_str Old string to free
 * @param new_str New string to duplicate
 * @return Pointer to duplicated new string, or NULL on failure
 */
static char* update_string(const char* old_str, const char* new_str)
{
    if(old_str != NULL)
    {
        Dmod_Free((void*)old_str);
    }
    return duplicate_string(new_str);
}

/**
 * @brief Normalize path by resolving "." and ".." components
 * @param path Input path (must be absolute, starting with '/')
 * @return Pointer to normalized path, or NULL on failure
 */
static char* normalize_path(const char* path)
{
    if(path == NULL || path[0] != '/')
    {
        return NULL;
    }

    size_t path_len = strlen(path);
    
    // Maximum possible components (each character could be a single-char component)
    // In practice: path_len / 2 + 1, but we use path_len for simplicity
    size_t max_components = path_len;
    char** components = (char**)Dmod_Malloc(sizeof(char*) * max_components);
    if(components == NULL)
    {
        return NULL;
    }

    int component_count = 0;
    
    // Parse path into components without modifying the original
    const char* p = path + 1; // Skip leading '/'
    const char* start = p;
    
    while(1)
    {
        if(*p == '/' || *p == '\0')
        {
            size_t len = p - start;
            if(len > 0)
            {
                // Create a temporary buffer for the component
                char* component = (char*)Dmod_Malloc(len + 1);
                if(component == NULL)
                {
                    // Cleanup on error
                    for(int i = 0; i < component_count; i++)
                    {
                        Dmod_Free(components[i]);
                    }
                    Dmod_Free(components);
                    return NULL;
                }
                
                memcpy(component, start, len);
                component[len] = '\0';
                
                if(strcmp(component, "..") == 0)
                {
                    // Go up one directory (pop from stack)
                    Dmod_Free(component);
                    if(component_count > 0)
                    {
                        Dmod_Free(components[component_count - 1]);
                        component_count--;
                    }
                }
                else if(strcmp(component, ".") != 0)
                {
                    // Regular component (skip ".")
                    components[component_count] = component;
                    component_count++;
                }
                else
                {
                    Dmod_Free(component);
                }
            }
            
            if(*p == '\0')
            {
                break;
            }
            
            start = p + 1;
        }
        p++;
    }

    // Calculate required size for normalized path
    size_t normalized_len = 1; // For root '/'
    for(int i = 0; i < component_count; i++)
    {
        normalized_len += 1 + strlen(components[i]); // '/' + component
    }

    char* normalized = (char*)Dmod_Malloc(normalized_len + 1);
    if(normalized == NULL)
    {
        // Cleanup on error
        for(int i = 0; i < component_count; i++)
        {
            Dmod_Free(components[i]);
        }
        Dmod_Free(components);
        return NULL;
    }

    // Build normalized path
    if(component_count == 0)
    {
        // Root directory
        strcpy(normalized, "/");
    }
    else
    {
        char* dest = normalized;
        for(int i = 0; i < component_count; i++)
        {
            *dest++ = '/';
            size_t comp_len = strlen(components[i]);
            memcpy(dest, components[i], comp_len);
            dest += comp_len;
            Dmod_Free(components[i]);
        }
        *dest = '\0';
    }

    Dmod_Free(components);
    return normalized;
}

/**
 * @brief Convert path to absolute path
 * @param path Input path
 * @return Pointer to absolute path, or NULL on failure
 */
static char* to_absolute_path(const char* path)
{
    if(path == NULL)
    {
        return NULL;
    }

    char* abs_path = NULL;

    if(path[0] == '/')
    {
        abs_path = duplicate_string(path);
    }
    else
    {
        size_t cwd_len = (g_cwd != NULL) ? strlen(g_cwd) : 0;
        size_t path_len = strlen(path);
        abs_path = (char*)Dmod_Malloc(cwd_len + 1 + path_len + 1);
        if(abs_path != NULL)
        {
            if(cwd_len > 0)
            {
                strcpy(abs_path, g_cwd);
                abs_path[cwd_len] = '/';
                strcpy(abs_path + cwd_len + 1, path);
            }
            else
            {
                strcpy(abs_path, "/");
                strcpy(abs_path + 1, path);
            }
        }
    }

    // Normalize the path to resolve "." and ".."
    if(abs_path != NULL)
    {
        char* normalized = normalize_path(abs_path);
        Dmod_Free(abs_path);
        return normalized;
    }

    return NULL;
}

/**
 * @brief Find free mount point entry
 * @return Pointer to free mount point entry, or NULL if none available
 */
static mount_point_t* find_free_mount_point(void)
{
    if(!is_initialized())
    {
        DMOD_LOG_ERROR("DMVFS is not initialized\n");
        return NULL;
    }

    for(int i = 0; i < g_max_mount_points; i++)
    {
        if(g_mount_points[i].mount_point == NULL && !g_mount_points[i].reserved)
        {
            return &g_mount_points[i];
        }
    }

    DMOD_LOG_ERROR("No free mount points available\n");
    return NULL;
}

/**
 * @brief Find mount point by path
 * @param mount_point Mount point path
 * @return Pointer to the mount point entry, or NULL if not found
 */
static mount_point_t* find_mount_point(const char* mount_point)
{
    if(!is_initialized())
    {
        DMOD_LOG_ERROR("DMVFS is not initialized\n");
        return NULL;
    }

    for(int i = 0; i < g_max_mount_points; i++)
    {
        if(g_mount_points[i].mount_point != NULL &&
           strcmp(g_mount_points[i].mount_point, mount_point) == 0)
        {
            return &g_mount_points[i];
        }
    }

    DMOD_LOG_WARN("Mount point '%s' not found\n", mount_point);
    return NULL;
}

/**
 * @brief Get mount point for a given path
 * @param path File path
 * @return Pointer to the mount point entry, or NULL if not found
 */
static mount_point_t* get_mount_point_for_path(const char* path)
{
    if(!is_initialized())
    {
        DMOD_LOG_ERROR("DMVFS is not initialized\n");
        return NULL;
    }

    mount_point_t* best_match = NULL;
    size_t best_match_length = 0;

    for(int i = 0; i < g_max_mount_points; i++)
    {
        if(g_mount_points[i].mount_point != NULL)
        {
            size_t mount_point_length = strlen(g_mount_points[i].mount_point);
            // Check if path starts with mount point and either:
            // - The mount point is the root "/" (special case - matches all paths)
            // - The mount point is exactly the path (path[mount_point_length] == '\0')
            // - The next character is a path separator (path[mount_point_length] == '/')
            // This ensures we match at path boundaries only
            bool is_root_mount = (mount_point_length == 1 && g_mount_points[i].mount_point[0] == '/');
            bool is_boundary_match = (path[mount_point_length] == '/' || path[mount_point_length] == '\0');
            
            if(strncmp(path, g_mount_points[i].mount_point, mount_point_length) == 0 &&
               (is_root_mount || is_boundary_match) &&
               mount_point_length > best_match_length)
            {
                best_match = &g_mount_points[i];
                best_match_length = mount_point_length;
            }
        }
    }

    if(best_match == NULL)
    {
        DMOD_LOG_WARN("No mount point found for path '%s'\n", path);
    }

    return best_match;
}

/**
 * @brief Get filesystem path from absolute path
 * @param abs_path Absolute path
 * @param mount_point Mount point entry
 * @return Pointer to the path to pass to filesystem (always starts with '/')
 */
static const char* get_fs_path(const char* abs_path, mount_point_t* mount_point)
{
    if (abs_path == NULL || mount_point == NULL || mount_point->mount_point == NULL)
    {
        return NULL;
    }

    size_t mount_len = strlen(mount_point->mount_point);
    const char* fs_path = abs_path + mount_len;
    
    // Special case: if mount point is "/" (root), the absolute path is already valid
    if (mount_len == 1 && mount_point->mount_point[0] == '/')
    {
        // abs_path is already the filesystem path (e.g., "/" or "/test.txt")
        return abs_path;
    }
    
    // Ensure the path always starts with '/', or return "/" for empty paths
    if (fs_path[0] != '/')
    {
        return "/";
    }
    
    return fs_path;
}

/**
 * @brief Check if a mount point is a direct child of a directory path
 * @param dir_path Absolute directory path (e.g., "/")
 * @param mount_path Mount point path (e.g., "/configs")
 * @return true if mount_path is a direct child of dir_path
 */
static bool is_direct_child_mount(const char* dir_path, const char* mount_path)
{
    if (!dir_path || !mount_path) {
        return false;
    }
    
    size_t dir_len = strlen(dir_path);
    size_t mount_len = strlen(mount_path);
    
    // Mount path must be longer than directory path
    if (mount_len <= dir_len) {
        return false;
    }
    
    // Check if mount_path starts with dir_path
    if (strncmp(dir_path, mount_path, dir_len) != 0) {
        return false;
    }
    
    // For root directory "/", check that mount path doesn't have more than one additional slash
    if (dir_len == 1 && dir_path[0] == '/') {
        // Find first slash after root
        const char* next_slash = strchr(mount_path + 1, '/');
        // It's a direct child if there's no slash after the first character
        return (next_slash == NULL);
    }
    
    // For non-root directories, ensure the mount point is exactly one level deeper
    // mount_path should be: dir_path + "/" + name (no additional slashes)
    const char* remainder = mount_path + dir_len;
    if (remainder[0] != '/') {
        return false;
    }
    
    // Check that there are no more slashes after this point
    const char* next_slash = strchr(remainder + 1, '/');
    return (next_slash == NULL);
}

/**
 * @brief Extract the base name from a path (last component)
 * @param path Full path (e.g., "/configs" or "/a/b/c")
 * @param buffer Buffer to store the base name
 * @param buffer_size Size of the buffer
 */
static void get_basename(const char* path, char* buffer, size_t buffer_size)
{
    if (!path || !buffer || buffer_size == 0) {
        return;
    }
    
    // Find the last slash
    const char* last_slash = strrchr(path, '/');
    if (!last_slash) {
        // No slash found, use the entire path
        strncpy(buffer, path, buffer_size - 1);
        buffer[buffer_size - 1] = '\0';
        return;
    }
    
    // If it's the root "/" itself
    if (last_slash == path && last_slash[1] == '\0') {
        buffer[0] = '\0';
        return;
    }
    
    // Copy everything after the last slash
    strncpy(buffer, last_slash + 1, buffer_size - 1);
    buffer[buffer_size - 1] = '\0';
}

/**
 * @brief Check that a handle given by the caller is an open file
 *
 * A closed handle has its magic cleared before it is freed, so no search is needed to refuse it.
 *
 * @param file_entry Handle to check (may be NULL)
 * @return true if it is open
 */
static bool file_is_valid(const file_t* file_entry)
{
    return file_entry != NULL
        && file_entry->magic == FILE_MAGIC
        && file_entry->mount_point != NULL
        && file_entry->fs_file != NULL;
}

/**
 * @brief Create a file entry and add it to the list of the open files
 * @note Must be called with g_mutex held.
 *
 * @return New entry, or NULL if the limit of the open files is reached or there is no memory
 */
static file_t* file_create(mount_point_t* mount_point, void* fs_file, int pid)
{
    if(!is_initialized())
    {
        DMOD_LOG_ERROR("DMVFS is not initialized\n");
        return NULL;
    }

    if(dmlist_size(g_open_files) >= (size_t)g_max_open_files)
    {
        DMOD_LOG_ERROR("No free file entries available\n");
        return NULL;
    }

    file_t* file_entry = Dmod_Malloc(sizeof(file_t));
    if(file_entry == NULL)
    {
        DMOD_LOG_ERROR("Failed to allocate file entry\n");
        return NULL;
    }

    file_entry->magic = FILE_MAGIC;
    file_entry->mount_point = mount_point;
    file_entry->fs_file = fs_file;
    file_entry->pid = pid;
    file_entry->busy_count = 0;

    if(!dmlist_push_back(g_open_files, file_entry))
    {
        DMOD_LOG_ERROR("Failed to add file entry\n");
        Dmod_Free(file_entry);
        return NULL;
    }

    return file_entry;
}

static int file_compare_pointer(const void* element, const void* key)
{
    return (element == key) ? 0 : 1;
}

static int file_compare_mount_point(const void* element, const void* key)
{
    const file_t* file_entry = element;
    return (file_entry->mount_point == key) ? 0 : 1;
}

static int file_compare_pid(const void* element, const void* key)
{
    const file_t* file_entry = element;
    const int* pid = key;
    return (file_entry->pid == *pid) ? 0 : 1;
}

/**
 * @brief Take a file entry out of the list and free it
 * @note Must be called with g_mutex held. The caller copies what it needs from the entry first.
 */
static void file_destroy(file_t* file_entry)
{
    dmlist_remove(g_open_files, file_entry, file_compare_pointer);
    file_entry->magic = 0;
    file_entry->mount_point = NULL;
    file_entry->fs_file = NULL;
    Dmod_Free(file_entry);
}

/**
 * @brief Close all files of a given mount point
 * @param mp_entry Pointer to the mount point entry
 * @return true on success, false on failure
 */
static bool close_all_file_of_mount_point(mount_point_t* mp_entry)
{
    if(!is_initialized())
    {
        DMOD_LOG_ERROR("DMVFS is not initialized\n");
        return false;
    }

    file_t* file_entry = dmlist_find(g_open_files, mp_entry, file_compare_mount_point);
    while(file_entry != NULL)
    {
        file_t* next = dmlist_find_next(g_open_files, file_entry, mp_entry, file_compare_mount_point);

        dmod_dmfsi_fclose_t close_func = (dmod_dmfsi_fclose_t)get_fs_function(mp_entry, FS_OP_FCLOSE);
        if(close_func != NULL)
        {
            if(close_func(mp_entry->mount_context, file_entry->fs_file) != 0)
            {
                DMOD_LOG_ERROR("Failed to close file in mount point '%s'\n", mp_entry->mount_point);
                return false;
            }
        }

        file_destroy(file_entry);
        file_entry = next;
    }

    return true;
}

/**
 * @brief Find file system by name
 * @note Loads the module when it is not loaded yet, so it must be called WITHOUT g_mutex held - see load_lock().
 *
 * @param fs_name Name of the file system
 * @return Pointer to the file system context, or NULL if not found
 */
static Dmod_Context_t* find_fs_by_name(const char* fs_name)
{
    if(!is_initialized())
    {
        DMOD_LOG_ERROR("DMVFS is not initialized\n");
        return NULL;
    }

    load_lock();
    Dmod_Context_t* fs_context = NULL;
    if(!Dmod_IsModuleLoaded(fs_name))
    {
        fs_context = Dmod_LoadModuleByName(fs_name);
        if(!Dmod_Enable(fs_context, false, NULL)
        || Dmod_GetDifFunction(fs_context, dmod_dmfsi_fopen_sig) == NULL )
        {
            DMOD_LOG_WARN("Module '%s' is not a valid file system\n", fs_name);
            Dmod_UnloadModule(fs_name, true);
            fs_context = NULL;
        }
    }
    else 
    {
        fs_context = Dmod_GetNextDifModule(dmod_dmfsi_fopen_sig, NULL);
        while(fs_context != NULL)
        {
            const char* moduleName = Dmod_GetName(fs_context);
            if(strcmp(moduleName, fs_name) == 0)
            {
                DMOD_LOG_VERBOSE("File system '%s' found\n", fs_name);
                load_unlock();
                return fs_context;
            }
            fs_context = Dmod_GetNextDifModule(dmod_dmfsi_fopen_sig, fs_context);
        }
    }
    if(fs_context)
    {
        DMOD_LOG_VERBOSE("File system '%s' found\n", fs_name);
    }
    else 
    {
        DMOD_LOG_WARN("File system '%s' not found\n", fs_name);
    }
    load_unlock();
    return fs_context;
}

/**
 * @brief Add mount point
 *
 * The file system's init runs WITHOUT g_mutex held: it usually does I/O - a littlefs reads its device, through
 * dmdevfs and the device's driver, which takes a lock of its own and may need dmvfs for its bus (dmspiflash reaches
 * its QSPI bus through a /dev node). Run under g_mutex, it deadlocked with a thread that held that driver lock and
 * waited for g_mutex. Under g_mutex only the slot is reserved and, once the init is done, published.
 *
 * @note Must be called without g_mutex held.
 *
 * @param mount_point Mount point path
 * @param fs_context File system context
 * @param config Configuration string for the file system (file system specific)
 * @return Pointer to the mount point entry, or NULL on failure
 */
static mount_point_t* add_mount_point(const char* mount_point, Dmod_Context_t* fs_context, const char* config)
{
    if(!is_initialized())
    {
        DMOD_LOG_ERROR("DMVFS is not initialized\n");
        return NULL;
    }

    if(fs_context == NULL)
    {
        DMOD_LOG_ERROR("Cannot add mount point '%s': Invalid file system context\n", mount_point);
        return NULL;
    }

    const char* module_name = Dmod_GetName(fs_context);
    if(module_name == NULL)
    {
        DMOD_LOG_ERROR("Cannot add mount point '%s': Failed to get module name\n", mount_point);
        return NULL;
    }

    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return NULL;
    }
    mount_point_t* slot = find_free_mount_point();
    if(slot != NULL)
    {
        slot->reserved = true;
    }
    unlock_mutex();
    if(slot == NULL)
    {
        return NULL;
    }

    Dmod_BeginUsage(module_name);

    dmfsi_context_t mount_context = NULL;
    dmod_dmfsi_init_t init_func = (dmod_dmfsi_init_t)Dmod_GetDifFunction(fs_context, dmod_dmfsi_init_sig);
    if(init_func != NULL)
    {
        mount_context = init_func(config);
        if(mount_context == NULL)
        {
            /* The file system's init says why; the caller (false below) decides if it is an error */
            DMOD_LOG_VERBOSE("Failed to initialize mount context for mount point '%s'\n", mount_point);
        }
    }
    char* path = (init_func == NULL || mount_context != NULL) ? Dmod_Malloc(strlen(mount_point) + 1) : NULL;
    fs_cache_t* cache = (path != NULL) ? create_fs_cache(fs_context) : NULL;
    if(cache == NULL)
    {
        if(mount_context != NULL)
        {
            DMOD_LOG_ERROR("Failed to allocate memory for mount point '%s'\n", mount_point);
            dmod_dmfsi_deinit_t deinit_func = (dmod_dmfsi_deinit_t)Dmod_GetDifFunction(fs_context, dmod_dmfsi_deinit_sig);
            if(deinit_func != NULL)
            {
                deinit_func(mount_context);
            }
        }
        Dmod_Free(path);
        Dmod_EndUsage(module_name);
        if(lock_mutex())
        {
            slot->reserved = false;
            unlock_mutex();
        }
        return NULL;
    }
    strcpy(path, mount_point);

    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return NULL;
    }
    slot->mount_context = mount_context;
    slot->fs_cache = cache;
    slot->fs_context = fs_context;
    slot->mount_point = path;
    slot->reserved = false;
    unlock_mutex();
    return slot;
}

/**
 * @brief Remove mount point
 *
 * Unpublished under g_mutex (no new operation finds it), deinitialized without it - for the same reason the init
 * runs without it, see add_mount_point().
 *
 * @note Must be called without g_mutex held, except from dmvfs_deinit() (the system going down).
 *
 * @param mount_point Mount point path
 * @return true on success, false on failure
 */
static bool remove_mount_point(const char* mount_point)
{
    if(!is_initialized())
    {
        DMOD_LOG_ERROR("DMVFS is not initialized\n");
        return false;
    }

    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return false;
    }
    mount_point_t* mp_entry = find_mount_point(mount_point);
    if(mp_entry == NULL)
    {
        unlock_mutex();
        DMOD_LOG_ERROR("Mount point '%s' not found\n", mount_point);
        return false;
    }
    if(mp_entry->ref_count > 0)
    {
        int busy = mp_entry->ref_count;
        unlock_mutex();
        DMOD_LOG_ERROR("Mount point '%s' is busy (%d in-flight operation(s)), cannot unmount\n", mount_point, busy);
        return false;
    }

    dmod_dmfsi_deinit_t deinit_func = (dmod_dmfsi_deinit_t)get_fs_function(mp_entry, FS_OP_DEINIT);
    dmfsi_context_t mount_context = mp_entry->mount_context;
    Dmod_Context_t* fs_context = mp_entry->fs_context;
    char* path = mp_entry->mount_point;
    fs_cache_t* cache = mp_entry->fs_cache;
    mp_entry->mount_point = NULL;
    mp_entry->mount_context = NULL;
    mp_entry->fs_cache = NULL;
    mp_entry->fs_context = NULL;
    mp_entry->reserved = true;
    unlock_mutex();

    if(deinit_func != NULL && deinit_func(mount_context) != 0)
    {
        DMOD_LOG_WARN("Failed to deinitialize mount context for mount point '%s'\n", path);
    }

    const char* module_name = Dmod_GetName(fs_context);
    if(module_name != NULL)
    {
        Dmod_EndUsage(module_name);
    }
    Dmod_Free(path);
    Dmod_Free(cache);

    if(lock_mutex())
    {
        mp_entry->reserved = false;
        unlock_mutex();
    }
    return true;
}

/**
 * @brief Initialize DMVFS
 * 
 * The function initializes the DMVFS with a specified maximum number of mount points.
 * It allocates memory for the mount points and creates a mutex for thread safety.
 * @param max_mount_points Maximum number of mount points
 * 
 * @return true on success, false on failure
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, bool, _init, (int max_mount_points, int max_open_files))
{
    if (is_initialized())
    {
        DMOD_LOG_WARN("DMVFS is already initialized\n");
        return false;
    }

    if (max_mount_points <= 0)
    {
        DMOD_LOG_ERROR("Invalid maximum mount points: %d\n", max_mount_points);
        return false;
    }

    g_mount_points = (mount_point_t*)Dmod_Malloc(sizeof(mount_point_t) * max_mount_points);
    if (g_mount_points == NULL)
    {
        DMOD_LOG_ERROR("Failed to allocate memory for mount points\n");
        return false;
    }

    g_open_files = dmlist_create();
    if (g_open_files == NULL)
    {
        DMOD_LOG_ERROR("Failed to create the list of open files\n");
        Dmod_Free(g_mount_points);
        g_mount_points = NULL;
        return false;
    }

    memset(g_mount_points, 0, sizeof(mount_point_t) * max_mount_points);
    g_max_mount_points = max_mount_points;
    g_max_open_files = max_open_files;

    g_mutex = Dmod_Mutex_New(true);
    if (g_mutex == NULL)
    {
        DMOD_LOG_WARN("We could not initialize mutex - working in critical-sections mode...\n");
    }

    g_cwd = duplicate_string("/");
    g_pwd = duplicate_string("/");
    if (g_cwd == NULL || g_pwd == NULL)
    {
        DMOD_LOG_ERROR("Failed to allocate memory for CWD or PWD\n");
        Dmod_Free(g_mount_points);
        g_mount_points = NULL;
        g_max_mount_points = 0;
        if (g_cwd) Dmod_Free((void*)g_cwd);
        if (g_pwd) Dmod_Free((void*)g_pwd);
        g_cwd = NULL;
        g_pwd = NULL;
        if(g_mutex != NULL)
        {
            Dmod_Mutex_Delete(g_mutex);
        }
        g_mutex = NULL;
        return false;
    }

    DMOD_LOG_INFO("== dmvfs ver %s ==\n", DMVFS_VERSION);
    DMOD_LOG_INFO("DMVFS initialized with max mount points: %d\n", max_mount_points);
    return true;
}

/**
 * @brief Reinitialize DMVFS mutex
 * 
 * The function reinitializes the DMVFS mutex by destroying the old mutex
 * and creating a new one. This is useful in scenarios where the mutex
 * needs to be reset or recreated.
 * 
 * @return true on success, false on failure
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, bool, _reinit_mutex, (void))
{
    if (!is_initialized())
    {
        DMOD_LOG_WARN("DMVFS is not initialized\n");
        return false;
    }

    if(g_mutex != NULL)
    {
        // Destroy the old mutex
        Dmod_Mutex_Delete(g_mutex);
    }

    // Create a new mutex
    g_mutex = Dmod_Mutex_New(true);
    if (g_mutex == NULL)
    {
        return false;
    }

    DMOD_LOG_INFO("DMVFS mutex reinitialized successfully\n");
    return true;
}

/**
 * @brief Deinitialize DMVFS
 * 
 * The function deinitializes the DMVFS by freeing allocated resources,
 * including the mount points and the mutex. It ensures that the DMVFS
 * is properly cleaned up and ready for reinitialization if needed.
 * 
 * @return true on success, false on failure
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, bool, _deinit, (void))
{
    if (!is_initialized())
    {
        DMOD_LOG_WARN("DMVFS is not initialized\n");
        return false;
    }

    if (!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return false;
    }

    // Free all mount points
    for (int i = 0; i < g_max_mount_points; i++)
    {
        if (g_mount_points[i].mount_point != NULL)
        {
            remove_mount_point(g_mount_points[i].mount_point);
        }
    }

    // Free the mount points array
    Dmod_Free(g_mount_points);
    for (file_t* file_entry = dmlist_pop_front(g_open_files); file_entry != NULL; file_entry = dmlist_pop_front(g_open_files))
    {
        file_entry->magic = 0;
        Dmod_Free(file_entry);
    }
    dmlist_destroy(g_open_files);
    g_open_files = NULL;
    g_max_open_files = 0;
    Dmod_Free(g_cwd);
    Dmod_Free(g_pwd);
    g_mount_points = NULL;
    g_max_mount_points = 0;

    // Destroy the mutex
    unlock_mutex();
    if(g_mutex != NULL)
    {
        Dmod_Mutex_Delete(g_mutex);
    }
    g_mutex = NULL;
    if(g_load_mutex != NULL)
    {
        Dmod_Mutex_Delete(g_load_mutex);
    }
    g_load_mutex = NULL;
    if(g_mount_mutex != NULL)
    {
        Dmod_Mutex_Delete(g_mount_mutex);
    }
    g_mount_mutex = NULL;

    /* The file systems above went away without a report: the system is going down */
    if(g_listener_mutex != NULL)
    {
        Dmod_Mutex_Delete(g_listener_mutex);
    }
    g_listener_mutex = NULL;

    DMOD_LOG_INFO("DMVFS deinitialized successfully\n");
    return true;
}

/**
 * @brief Get maximum number of mount points
 * 
 * @return Maximum number of mount points
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _get_max_mount_points, (void))
{
    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }
    int result = g_max_mount_points;
    unlock_mutex();
    return result;
}

/**
 * @brief Get maximum number of open files
 * 
 * @return Maximum number of open files
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _get_max_open_files, (void))
{
    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }
    int result = g_max_open_files;
    unlock_mutex();
    return result;
}

/**
 * @brief Mount file system
 * 
 * The function mounts a file system by its name at the specified mount point.
 * It initializes the file system using its init function and registers the
 * mount point in the DMVFS.
 * 
 * @param fs_name Name of the file system to mount
 * @param mount_point Mount point path
 * @param config Configuration string for the file system (file system specific)
 * @return true on success, false on failure
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, bool, _mount_fs, (const char* fs_name, const char* mount_point, const char* config))
{   
    if(!is_initialized())
    {
        DMOD_LOG_ERROR("DMVFS is not initialized\n");
        return false;
    }

    /* Unlocked: loading the module reads the file systems, see load_lock() */
    Dmod_Context_t* fs_context = find_fs_by_name(fs_name);
    if(fs_context == NULL)
    {
        DMOD_LOG_ERROR("Cannot mount file system '%s': Not found\n", fs_name);
        return false;
    }

    /* Without g_mutex, but one mount at a time: the file system's init does I/O, see add_mount_point() */
    mount_lock();
    mount_point_t* mp_entry = add_mount_point(mount_point, fs_context, config);
    mount_unlock();
    if(mp_entry == NULL)
    {
        DMOD_LOG_VERBOSE("Cannot mount file system '%s'\n", fs_name);
        return false;
    }

    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return false;
    }
    dmfsi_context_t mount_context = mp_entry->mount_context;
    unlock_mutex();

    /* Unlocked: the mount is now fully registered, so this is the first
     * point at which it's safe to tell the file system its own absolute
     * mount path (which we already have in hand - mount_point, the same
     * string the caller asked to mount at), so it can push that down to
     * anything that was waiting on it (e.g. dmdevfs notifying its own
     * drivers). */
    dmod_dmfsi_mounted_t mounted_func = (dmod_dmfsi_mounted_t)Dmod_GetDifFunction(fs_context, dmod_dmfsi_mounted_sig);
    if(mounted_func != NULL)
    {
        mounted_func(mount_context, mount_point);
    }

    DMOD_LOG_INFO("File system '%s' mounted at '%s' successfully\n", fs_name, mount_point);

    notify_mount_listeners(mount_point, true);
    return true;
}

/**
 * @brief Unmount file system
 * 
 * The function unmounts a file system at the specified mount point.
 * It deinitializes the file system using its deinit function and removes
 * the mount point from the DMVFS.
 * 
 * @param mount_point Mount point path
 * @return true on success, false on failure
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, bool, _unmount_fs, (const char* mount_point))
{
    if(!is_initialized())
    {
        DMOD_LOG_ERROR("DMVFS is not initialized\n");
        return false;
    }

    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return false;
    }
    bool exists = false;
    for(int i = 0; i < g_max_mount_points && !exists; i++)
    {
        exists = g_mount_points[i].mount_point != NULL && strcmp(g_mount_points[i].mount_point, mount_point) == 0;
    }
    unlock_mutex();
    if(!exists)
    {
        DMOD_LOG_ERROR("Cannot unmount file system at mount point '%s': Not mounted\n", mount_point);
        return false;
    }

    /* While the file system is still usable: what was started from it stops first */
    notify_mount_listeners(mount_point, false);

    /* Without g_mutex, but one unmount at a time: the file system's deinit does I/O, see remove_mount_point() */
    mount_lock();
    bool removed = remove_mount_point(mount_point);
    mount_unlock();
    if(!removed)
    {
        DMOD_LOG_ERROR("Cannot unmount file system at mount point '%s'\n", mount_point);
        notify_mount_listeners(mount_point, true);
        return false;
    }

    DMOD_LOG_INFO("File system at mount point '%s' unmounted successfully\n", mount_point);
    return true;
}

/**
 * @brief Read the mount point at @p index of the ones there are now
 *
 * For a module implementing dmfsi's _mount_changed dif enabled when file systems are mounted already:
 *
 *     char path[64];
 *     for(int i = 0; dmvfs_get_mount_point(i, path, sizeof(path)) == 0; i++) { ... }
 *
 * @param index  0 for the first one
 * @param buffer Receives the mount point path
 * @param size   Size of @p buffer
 *
 * @retval 0       @p buffer holds the mount point
 * @retval -ENOENT There are not that many mount points
 * @retval -ERANGE @p buffer is too small
 * @retval -EINVAL @p buffer is NULL or @p index negative
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _get_mount_point, (int index, char* buffer, size_t size))
{
    if(buffer == NULL || size == 0 || index < 0)
    {
        return -EINVAL;
    }
    if(!is_initialized() || !lock_mutex())
    {
        return -ENOENT;
    }

    int result = -ENOENT;
    int found = 0;
    for(int i = 0; i < g_max_mount_points && result == -ENOENT; i++)
    {
        const char* mount_point = g_mount_points[i].mount_point;
        if(mount_point == NULL || found++ != index)
        {
            continue;
        }
        size_t len = strlen(mount_point);
        if(len >= size)
        {
            result = -ERANGE;
            break;
        }
        memcpy(buffer, mount_point, len + 1);
        result = 0;
    }
    unlock_mutex();
    return result;
}

/**
 * @brief Open a file in the DMVFS
 * 
 * This function opens a file at the specified path with the given mode and attributes.
 * It resolves the mount point for the file, invokes the file system's open function,
 * and registers the file in the DMVFS open file table.
 * 
 * @param fp Pointer to store the file handle
 * @param path Path to the file to open
 * @param mode File open mode (e.g., read, write)
 * @param attr File attributes
 * @param pid Process ID of the caller
 * 
 * @return 0 on success, -1 on failure
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _fopen, (void** fp, const char* path, int mode, int attr, int pid))
{
    if (!is_initialized())
    {
        DMOD_LOG_ERROR("DMVFS is not initialized\n");
        return -1;
    }

    if (fp == NULL || path == NULL)
    {
        DMOD_LOG_ERROR("Invalid arguments to _fopen\n");
        return -1;
    }

    if (!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }

    const char* abs_path = to_absolute_path(path);
    if (abs_path == NULL)
    {
        DMOD_LOG_ERROR("Failed to resolve absolute path for '%s'\n", path);
        unlock_mutex();
        return -1;
    }

    mount_point_t* mp_entry = get_mount_point_for_path(abs_path);
    if (mp_entry == NULL)
    {
        DMOD_LOG_ERROR("No mount point found for path '%s'\n", abs_path);
        Dmod_Free((void*)abs_path);
        unlock_mutex();
        return -1;
    }

    dmod_dmfsi_fopen_t fopen_func = (dmod_dmfsi_fopen_t)get_fs_function(mp_entry, FS_OP_FOPEN);
    if (fopen_func == NULL)
    {
        DMOD_LOG_ERROR("File system does not support fopen for path '%s'\n", abs_path);
        Dmod_Free((void*)abs_path);
        unlock_mutex();
        return -1;
    }

    dmfsi_context_t mount_context = mp_entry->mount_context;
    const char* fs_path = get_fs_path(abs_path, mp_entry);
    mount_point_acquire(mp_entry);
    unlock_mutex();

    /* Unlocked: opening a file can block (e.g. a device driver waiting for
     * hardware to become ready) and must not hold up every other task's
     * file I/O while it does. mount_point_acquire() keeps mp_entry alive
     * against a concurrent _unmount_fs() of the same mount point. */
    void* fs_file = NULL;
    int result = fopen_func(mount_context, &fs_file, fs_path, mode, attr);
    Dmod_Free((void*)abs_path);
    mount_point_release(mp_entry);

    if (fs_file == NULL || result != 0)
    {
        DMOD_LOG_ERROR("Failed to open file '%s'\n", path);
        return -1;
    }

    if (!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }

    file_t* file_entry = file_create(mp_entry, fs_file, pid);
    if (file_entry == NULL)
    {
        unlock_mutex();
        return -1;
    }

    *fp = file_entry;

    unlock_mutex();
    DMOD_LOG_VERBOSE("File '%s' opened successfully\n", path);
    return 0;
}

/**
 * @brief Close an open file in the DMVFS
 * 
 * This function closes a file that was previously opened in the DMVFS.
 * It invokes the file system's close function and removes the file
 * from the DMVFS open file table.
 * 
 * @param fp Pointer to the file handle to close
 * 
 * @return 0 on success, -1 on failure
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _fclose, (void* fp))
{
    if (!is_initialized())
    {
        DMOD_LOG_ERROR("DMVFS is not initialized\n");
        return -1;
    }

    if (fp == NULL)
    {
        DMOD_LOG_ERROR("Invalid file pointer\n");
        return -1;
    }

    file_t* file_entry = (file_t*)fp;

    if (!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }

    if (!file_is_valid(file_entry))
    {
        DMOD_LOG_ERROR("Invalid file entry\n");
        unlock_mutex();
        return -1;
    }

    if (file_entry->busy_count > 0)
    {
        DMOD_LOG_ERROR("File is in use by another operation, cannot close\n");
        unlock_mutex();
        return -1;
    }

    dmod_dmfsi_fclose_t fclose_func = (dmod_dmfsi_fclose_t)get_fs_function(file_entry->mount_point, FS_OP_FCLOSE);

    if (fclose_func == NULL)
    {
        DMOD_LOG_ERROR("File system does not support fclose\n");
        file_destroy(file_entry);
        unlock_mutex();
        return -1;
    }

    /* Clear the slot before releasing the lock so no new operation can be
     * pinned (via file_acquire()) against this fp once we let go of the
     * driver's fclose_func() - which, like the read/write path, must not
     * run while holding the global DMVFS mutex. */
    dmfsi_context_t mount_context = file_entry->mount_point->mount_context;
    void* fs_file = file_entry->fs_file;
    file_destroy(file_entry);
    unlock_mutex();

    if (fclose_func(mount_context, fs_file) != 0)
    {
        DMOD_LOG_ERROR("Failed to close file\n");
        return -1;
    }

    DMOD_LOG_VERBOSE("File closed successfully\n");
    return 0;
}

/**
 * @brief Close all open files for a given process ID
 * 
 * This function iterates through the open file table and closes all files
 * associated with the specified process ID. It invokes the file system's
 * close function for each file and removes the file from the DMVFS open file table.
 * 
 * @param pid Process ID whose files should be closed
 * 
 * @return 0 on success, -1 on failure
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _fclose_process, (int pid))
{
    if (!is_initialized())
    {
        DMOD_LOG_ERROR("DMVFS is not initialized\n");
        return -1;
    }

    bool success = true;

    /* Close matching files one at a time, each under its own short lock,
     * so fclose_func() (which may block) never runs while g_mutex is held -
     * same reasoning as _fclose(). Entries currently pinned by an in-flight
     * read/write (busy_count > 0) are skipped, same as a direct _fclose()
     * would refuse them. */
    /* Every pass either removes one file of the process or moves "last" one file further along the list, and the
     * list is finite - the loop ends when no file of the process is left after "last". */
    file_t* last = NULL;
    file_t* file_entry = NULL;
    do
    {
        if (!lock_mutex())
        {
            DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
            return -1;
        }

        file_entry = (last == NULL)
            ? dmlist_find(g_open_files, &pid, file_compare_pid)
            : dmlist_find_next(g_open_files, last, &pid, file_compare_pid);

        if (file_entry == NULL)
        {
            unlock_mutex();
        }
        else if (file_entry->busy_count > 0)
        {
            DMOD_LOG_WARN("File for process ID %d is in use, skipping close\n", pid);
            unlock_mutex();
            success = false;
            last = file_entry;
        }
        else
        {
            dmod_dmfsi_fclose_t fclose_func = (dmod_dmfsi_fclose_t)get_fs_function(file_entry->mount_point, FS_OP_FCLOSE);
            dmfsi_context_t mount_context = file_entry->mount_point->mount_context;
            void* fs_file = file_entry->fs_file;

            file_destroy(file_entry);
            unlock_mutex();
            last = NULL;

            if (fclose_func != NULL && fclose_func(mount_context, fs_file) != 0)
            {
                DMOD_LOG_ERROR("Failed to close file for process ID %d\n", pid);
                success = false;
            }
        }
    } while (file_entry != NULL);

    if (success)
    {
        DMOD_LOG_VERBOSE("All files for process ID %d closed successfully\n", pid);
        return 0;
    }
    else
    {
        DMOD_LOG_ERROR("Failed to close some files for process ID %d\n", pid);
        return -1;
    }
}

/**
 * @brief Read data from an open file in the DMVFS
 * 
 * This function reads data from a file that was previously opened in the DMVFS.
 * It invokes the file system's read function and updates the read_bytes parameter
 * with the number of bytes actually read.
 * 
 * @param fp Pointer to the file handle
 * @param buf Buffer to store the read data
 * @param size Number of bytes to read
 * @param read_bytes Pointer to store the number of bytes actually read
 * 
 * @return 0 on success, -1 on failure
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _fread, (void* fp, void* buf, size_t size, size_t* read_bytes))
{
    if (!is_initialized())
    {
        DMOD_LOG_ERROR("DMVFS is not initialized\n");
        return -1;
    }

    if (fp == NULL || buf == NULL || size == 0)
    {
        DMOD_LOG_ERROR("Invalid arguments to _fread\n");
        return -1;
    }

    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }

    file_t* file_entry = (file_t*)fp;

    if (!file_is_valid(file_entry))
    {
        DMOD_LOG_ERROR("Invalid file entry\n");
        unlock_mutex();
        return -1;
    }

    dmod_dmfsi_fread_t fread_func = (dmod_dmfsi_fread_t)get_fs_function(file_entry->mount_point, FS_OP_FREAD);

    if (fread_func == NULL)
    {
        DMOD_LOG_ERROR("File system does not support fread\n");
        unlock_mutex();
        return -1;
    }

    dmfsi_context_t mount_context = file_entry->mount_point->mount_context;
    void* fs_file = file_entry->fs_file;
    file_acquire(file_entry);
    unlock_mutex();

    /* Deliberately unlocked: fread_func() may legitimately block for a long
     * time (e.g. waiting for UART RX data), and it must not hold the global
     * DMVFS mutex while doing so - otherwise every other task's file I/O
     * freezes for as long as this call blocks. file_acquire()/file_release()
     * keep this file_t slot pinned so a concurrent _fclose() cannot free it
     * out from under us. */
    size_t bytes_read = 0;
    int result = fread_func(mount_context, fs_file, buf, size, &bytes_read);

    file_release(file_entry);

    if (read_bytes)
    {
        *read_bytes = bytes_read;
    }

    if (result != 0)
    {
        DMOD_LOG_ERROR("Failed to read from file\n");
        return -1;
    }

    DMOD_LOG_VERBOSE("Read %zu bytes from file\n", bytes_read);
    return 0;
}

/**
 * @brief Write data to an open file in the DMVFS
 *
 * This function writes data to a file that was previously opened in the DMVFS.
 * It invokes the file system's write function and updates the written_bytes parameter
 * with the number of bytes actually written.
 *
 * @param fp Pointer to the file handle
 * @param buf Buffer containing the data to write
 * @param size Number of bytes to write
 * @param written_bytes Pointer to store the number of bytes actually written
 *
 * @return 0 on success, -1 on failure
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _fwrite, (void* fp, const void* buf, size_t size, size_t* written_bytes))
{
    if (!is_initialized())
    {
        DMOD_LOG_ERROR("DMVFS is not initialized\n");
        return -1;
    }

    if (fp == NULL || buf == NULL || size == 0)
    {
        DMOD_LOG_ERROR("Invalid arguments to _fwrite\n");
        return -1;
    }

    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }

    file_t* file_entry = (file_t*)fp;

    if (!file_is_valid(file_entry))
    {
        DMOD_LOG_ERROR("Invalid file entry\n");
        unlock_mutex();
        return -1;
    }

    dmod_dmfsi_fwrite_t fwrite_func = (dmod_dmfsi_fwrite_t)get_fs_function(file_entry->mount_point, FS_OP_FWRITE);

    if (fwrite_func == NULL)
    {
        DMOD_LOG_ERROR("File system does not support fwrite\n");
        unlock_mutex();
        return -1;
    }

    dmfsi_context_t mount_context = file_entry->mount_point->mount_context;
    void* fs_file = file_entry->fs_file;
    file_acquire(file_entry);
    unlock_mutex();

    /* Unlocked for the same reason as _fread() above - a write can block
     * (e.g. a full TX ring waiting for space) and must not hold up every
     * other file operation in the system while it does. */
    size_t bytes_written = 0;
    int result = fwrite_func(mount_context, fs_file, buf, size, &bytes_written);

    file_release(file_entry);

    if (written_bytes)
    {
        *written_bytes = bytes_written;
    }

    if (result != 0)
    {
        DMOD_LOG_ERROR("Failed to write to file\n");
        return -1;
    }

    DMOD_LOG_VERBOSE("Wrote %zu bytes to file\n", bytes_written);
    return 0;
}

/**
 * @brief Seek to a position in an open file in the DMVFS
 *
 * This function sets the file position for a file previously opened in the DMVFS.
 * It invokes the file system's lseek function.
 *
 * @param fp Pointer to the file handle
 * @param offset Offset to seek to
 * @param whence Seek mode (SEEK_SET, SEEK_CUR, SEEK_END)
 *
 * @return New offset on success, -1 on failure
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 2.0, dmfsi_offset_t, _lseek, (void* fp, dmfsi_offset_t offset, int whence))
{
    if (!is_initialized())
    {
        DMOD_LOG_ERROR("DMVFS is not initialized\n");
        return -1;
    }
    
    if (fp == NULL)
    {
        DMOD_LOG_ERROR("Invalid file pointer\n");
        return -1;
    }

    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }

    file_t* file_entry = (file_t*)fp;
    if (!file_is_valid(file_entry))
    {
        DMOD_LOG_ERROR("Invalid file entry\n");
        unlock_mutex();
        return -1;
    }

    dmod_dmfsi_lseek_t lseek_func = (dmod_dmfsi_lseek_t)get_fs_function(file_entry->mount_point, FS_OP_LSEEK);

    if (lseek_func == NULL)
    {
        DMOD_LOG_ERROR("File system does not support lseek\n");
        unlock_mutex();
        return -1;
    }

    dmfsi_context_t mount_context = file_entry->mount_point->mount_context;
    void* fs_file = file_entry->fs_file;
    file_acquire(file_entry);
    unlock_mutex();

    dmfsi_offset_t result = lseek_func(mount_context, fs_file, offset, whence);

    file_release(file_entry);

    if (result < 0)
    {
        DMOD_LOG_ERROR("Failed to seek in file\n");
        return -1;
    }

    return result;
}

/**
 * @brief Get the current position in an open file in the DMVFS
 *
 * This function returns the current file position for a file previously opened in the DMVFS.
 * It invokes the file system's ftell function.
 *
 * @param fp Pointer to the file handle
 *
 * @return Current offset on success, -1 on failure
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 2.0, dmfsi_offset_t, _ftell, (void* fp))
{
    if (!is_initialized())
    {
        DMOD_LOG_ERROR("DMVFS is not initialized\n");
        return -1;
    }
    if (fp == NULL)
    {
        DMOD_LOG_ERROR("Invalid file pointer\n");
        return -1;
    }

    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }

    file_t* file_entry = (file_t*)fp;
    if (!file_is_valid(file_entry))
    {
        DMOD_LOG_ERROR("Invalid file entry\n");
        unlock_mutex();
        return -1;
    }
    dmod_dmfsi_tell_t ftell_func = (dmod_dmfsi_tell_t)get_fs_function(file_entry->mount_point, FS_OP_TELL);
    if (ftell_func == NULL)
    {
        DMOD_LOG_ERROR("File system does not support ftell\n");
        unlock_mutex();
        return -1;
    }

    dmfsi_context_t mount_context = file_entry->mount_point->mount_context;
    void* fs_file = file_entry->fs_file;
    file_acquire(file_entry);
    unlock_mutex();

    dmfsi_offset_t result = ftell_func(mount_context, fs_file);

    file_release(file_entry);

    if (result < 0)
    {
        DMOD_LOG_ERROR("Failed to get file position\n");
        return -1;
    }
    return result;
}

/**
 * @brief Check if end-of-file has been reached for a DMVFS file
 *
 * @param fp Pointer to the file handle
 * @return 1 if EOF, 0 otherwise, -1 on error
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _feof, (void* fp))
{
    if (!is_initialized())
    {
        DMOD_LOG_ERROR("DMVFS is not initialized\n");
        return -1;
    }
    
    if (fp == NULL)
    {
        DMOD_LOG_ERROR("Invalid file pointer\n");
        return -1;
    }

    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }

    file_t* file_entry = (file_t*)fp;
    if (!file_is_valid(file_entry))
    {
        DMOD_LOG_ERROR("Invalid file entry\n");
        unlock_mutex();
        return -1;
    }

    dmod_dmfsi_eof_t feof_func = (dmod_dmfsi_eof_t)get_fs_function(file_entry->mount_point, FS_OP_EOF);

    if (feof_func == NULL)
    {
        DMOD_LOG_ERROR("File system does not support feof\n");
        unlock_mutex();
        return -1;
    }

    dmfsi_context_t mount_context = file_entry->mount_point->mount_context;
    void* fs_file = file_entry->fs_file;
    file_acquire(file_entry);
    unlock_mutex();

    int result = feof_func(mount_context, fs_file);

    file_release(file_entry);
    return result;
}

/**
 * @brief Flush file buffers for a DMVFS file
 *
 * @param fp Pointer to the file handle
 * @return 0 on success, -1 on error
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _fflush, (void* fp))
{
    if (!is_initialized())
    {
        DMOD_LOG_ERROR("DMVFS is not initialized\n");
        return -1;
    }
    
    if (fp == NULL)
    {
        DMOD_LOG_ERROR("Invalid file pointer\n");
        return -1;
    }

    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }

    file_t* file_entry = (file_t*)fp;
    if (!file_is_valid(file_entry))
    {
        DMOD_LOG_ERROR("Invalid file entry\n");
        unlock_mutex();
        return -1;
    }

    dmod_dmfsi_fflush_t fflush_func = (dmod_dmfsi_fflush_t)get_fs_function(file_entry->mount_point, FS_OP_FFLUSH);

    if (fflush_func == NULL)
    {
        DMOD_LOG_ERROR("File system does not support fflush\n");
        unlock_mutex();
        return -1;
    }

    dmfsi_context_t mount_context = file_entry->mount_point->mount_context;
    void* fs_file = file_entry->fs_file;
    file_acquire(file_entry);
    unlock_mutex();

    int result = fflush_func(mount_context, fs_file);

    file_release(file_entry);
    return result;
}

/**
 * @brief Get error status for a DMVFS file
 *
 * @param fp Pointer to the file handle
 * @return Error code or 0 if no error
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _error, (void* fp))
{
    if (!is_initialized())
    {
        DMOD_LOG_ERROR("DMVFS is not initialized\n");
        return -1;
    }
    
    if (fp == NULL)
    {
        DMOD_LOG_ERROR("Invalid file pointer\n");
        return -1;
    }

    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }

    file_t* file_entry = (file_t*)fp;
    if (!file_is_valid(file_entry))
    {
        DMOD_LOG_ERROR("Invalid file entry\n");
        unlock_mutex();
        return -1;
    }

    dmod_dmfsi_error_t error_func = (dmod_dmfsi_error_t)get_fs_function(file_entry->mount_point, FS_OP_ERROR);

    if (error_func == NULL)
    {
        DMOD_LOG_ERROR("File system does not support error\n");
        unlock_mutex();
        return -1;
    }

    dmfsi_context_t mount_context = file_entry->mount_point->mount_context;
    void* fs_file = file_entry->fs_file;
    file_acquire(file_entry);
    unlock_mutex();

    int result = error_func(mount_context, fs_file);

    file_release(file_entry);
    return result;
}

/**
 * @brief Remove a file in DMVFS
 *
 * @param path Path to the file
 * @return 0 on success, -1 on error
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _remove, (const char* path))
{
    if (!is_initialized() || path == NULL)
        return -1;
    
    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }
    
    const char* abs_path = to_absolute_path(path);
    if (!abs_path)
    {
        unlock_mutex();
        return -1;
    }
    mount_point_t* mp_entry = get_mount_point_for_path(abs_path);
    if (!mp_entry)
    {
        Dmod_Free((void*)abs_path);
        unlock_mutex();
        return -1;
    }
    dmod_dmfsi_unlink_t remove_func = (dmod_dmfsi_unlink_t)get_fs_function(mp_entry, FS_OP_UNLINK);
    int result = -1;
    if (remove_func) {
        dmfsi_context_t mount_context = mp_entry->mount_context;
        const char* fs_path = get_fs_path(abs_path, mp_entry);
        mount_point_acquire(mp_entry);
        unlock_mutex();

        result = remove_func(mount_context, fs_path);

        Dmod_Free((void*)abs_path);
        mount_point_release(mp_entry);
        return result;
    }
    Dmod_Free((void*)abs_path);
    unlock_mutex();
    return result;
}

/**
 * @brief Rename a file in DMVFS
 *
 * @param oldpath Old file path
 * @param newpath New file path
 * @return 0 on success, -1 on error
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _rename, (const char* oldpath, const char* newpath))
{
    if (!is_initialized() || oldpath == NULL || newpath == NULL)
        return -1;
    
    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }
    
    const char* abs_old = to_absolute_path(oldpath);
    const char* abs_new = to_absolute_path(newpath);
    if (!abs_old || !abs_new)
    {
        if (abs_old) Dmod_Free((void*)abs_old);
        if (abs_new) Dmod_Free((void*)abs_new);
        unlock_mutex();
        return -1;
    }
    mount_point_t* mp_entry = get_mount_point_for_path(abs_old);
    if (!mp_entry)
    {
        Dmod_Free((void*)abs_old);
        Dmod_Free((void*)abs_new);
        unlock_mutex();
        return -1;
    }
    dmod_dmfsi_rename_t rename_func = (dmod_dmfsi_rename_t)get_fs_function(mp_entry, FS_OP_RENAME);
    int result = -1;
    if (rename_func) {
        dmfsi_context_t mount_context = mp_entry->mount_context;
        const char* fs_path_old = get_fs_path(abs_old, mp_entry);
        const char* fs_path_new = get_fs_path(abs_new, mp_entry);
        mount_point_acquire(mp_entry);
        unlock_mutex();

        result = rename_func(mount_context, fs_path_old, fs_path_new);

        Dmod_Free((void*)abs_old);
        Dmod_Free((void*)abs_new);
        mount_point_release(mp_entry);
        return result;
    }
    Dmod_Free((void*)abs_old);
    Dmod_Free((void*)abs_new);
    unlock_mutex();
    return result;
}

/**
 * @brief Perform an ioctl operation on a DMVFS file
 *
 * @param fp Pointer to the file handle
 * @param command Ioctl command
 * @param arg Argument for the command
 * @return 0 on success, -1 on error
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _ioctl, (void* fp, int command, void* arg))
{
    if (!is_initialized() || fp == NULL)
        return -1;
    
    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }
    
    file_t* file_entry = (file_t*)fp;
    if (!file_is_valid(file_entry))
    {
        unlock_mutex();
        return -1;
    }
    dmod_dmfsi_ioctl_t ioctl_func = (dmod_dmfsi_ioctl_t)get_fs_function(file_entry->mount_point, FS_OP_IOCTL);
    if (!ioctl_func)
    {
        unlock_mutex();
        return -1;
    }

    dmfsi_context_t mount_context = file_entry->mount_point->mount_context;
    void* fs_file = file_entry->fs_file;
    file_acquire(file_entry);
    unlock_mutex();

    int result = ioctl_func(mount_context, fs_file, command, arg);

    file_release(file_entry);
    return result;
}

/**
 * @brief Synchronize a DMVFS file (flush to disk)
 *
 * @param fp Pointer to the file handle
 * @return 0 on success, -1 on error
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _sync, (void* fp))
{
    if (!is_initialized() || fp == NULL)
        return -1;
    
    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }
    
    file_t* file_entry = (file_t*)fp;
    if (!file_is_valid(file_entry))
    {
        unlock_mutex();
        return -1;
    }
    dmod_dmfsi_sync_t sync_func = (dmod_dmfsi_sync_t)get_fs_function(file_entry->mount_point, FS_OP_SYNC);
    if (!sync_func)
    {
        unlock_mutex();
        return -1;
    }

    dmfsi_context_t mount_context = file_entry->mount_point->mount_context;
    void* fs_file = file_entry->fs_file;
    file_acquire(file_entry);
    unlock_mutex();

    int result = sync_func(mount_context, fs_file);

    file_release(file_entry);
    return result;
}

/**
 * @brief Get file status information in DMVFS
 *
 * @param path Path to the file
 * @param stat Pointer to stat structure to fill
 * @return 0 on success, -1 on error
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 2.0, int, _stat, (const char* path, dmfsi_stat_t* stat))
{
    if (!is_initialized() || path == NULL || stat == NULL)
        return -1;
    
    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }
    
    const char* abs_path = to_absolute_path(path);
    if (!abs_path)
    {
        unlock_mutex();
        return -1;
    }
    mount_point_t* mp_entry = get_mount_point_for_path(abs_path);
    if (!mp_entry)
    {
        Dmod_Free((void*)abs_path);
        unlock_mutex();
        return -1;
    }
    dmod_dmfsi_stat_t stat_func = (dmod_dmfsi_stat_t)get_fs_function(mp_entry, FS_OP_STAT);
    int result = -1;
    if (stat_func) {
        dmfsi_context_t mount_context = mp_entry->mount_context;
        const char* fs_path = get_fs_path(abs_path, mp_entry);
        mount_point_acquire(mp_entry);
        unlock_mutex();

        result = stat_func(mount_context, fs_path, stat);

        Dmod_Free((void*)abs_path);
        mount_point_release(mp_entry);
        return result;
    }
    Dmod_Free((void*)abs_path);
    unlock_mutex();
    return result;
}

DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _statfs, (const char* path, dmfsi_statfs_t* stat))
{
    if (!is_initialized() || path == NULL || stat == NULL)
        return -EINVAL;
    if (!lock_mutex())
        return -EIO;

    const char* abs_path = to_absolute_path(path);
    if (abs_path == NULL)
    {
        unlock_mutex();
        return -ENOMEM;
    }
    mount_point_t* entry = get_mount_point_for_path(abs_path);
    Dmod_Free((void*)abs_path);
    if (entry == NULL)
    {
        unlock_mutex();
        return -ENOENT;
    }

    dmod_dmfsi_statfs_t query = (dmod_dmfsi_statfs_t)get_fs_function(entry, FS_OP_STATFS);
    if (query == NULL)
    {
        unlock_mutex();
        return -ENOTSUP;
    }

    dmfsi_context_t context = entry->mount_context;
    mount_point_acquire(entry);
    unlock_mutex();
    int result = query(context, stat);
    mount_point_release(entry);
    return result;
}

/**
 * @brief Read a character from a DMVFS file
 *
 * @param fp Pointer to the file handle
 * @return Character read, or -1 on error
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _getc, (void* fp))
{
    if (!is_initialized() || fp == NULL)
        return -1;
    
    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }
    
    file_t* file_entry = (file_t*)fp;
    if (!file_is_valid(file_entry))
    {
        unlock_mutex();
        return -1;
    }
    dmod_dmfsi_getc_t getc_func = (dmod_dmfsi_getc_t)get_fs_function(file_entry->mount_point, FS_OP_GETC);
    if (!getc_func)
    {
        unlock_mutex();
        return -1;
    }

    dmfsi_context_t mount_context = file_entry->mount_point->mount_context;
    void* fs_file = file_entry->fs_file;
    file_acquire(file_entry);
    unlock_mutex();

    /* Unlocked - getc() on a tty/UART-backed file can block waiting for a
     * byte to arrive, same as _fread(). */
    int result = getc_func(mount_context, fs_file);

    file_release(file_entry);
    return result;
}

/**
 * @brief Write a character to a DMVFS file
 *
 * @param fp Pointer to the file handle
 * @param c Character to write
 * @return Character written, or -1 on error
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _putc, (void* fp, int c))
{
    if (!is_initialized() || fp == NULL)
        return -1;
    
    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }
    
    file_t* file_entry = (file_t*)fp;
    if (!file_is_valid(file_entry))
    {
        unlock_mutex();
        return -1;
    }
    dmod_dmfsi_putc_t putc_func = (dmod_dmfsi_putc_t)get_fs_function(file_entry->mount_point, FS_OP_PUTC);
    if (!putc_func)
    {
        unlock_mutex();
        return -1;
    }

    dmfsi_context_t mount_context = file_entry->mount_point->mount_context;
    void* fs_file = file_entry->fs_file;
    file_acquire(file_entry);
    unlock_mutex();

    int result = putc_func(mount_context, fs_file, c);

    file_release(file_entry);
    return result;
}

/**
 * @brief Change the permissions of a file in DMVFS
 *
 * This function changes the permissions of a file at the specified path.
 * It resolves the mount point for the file and invokes the file system's chmod function.
 *
 * @param path Path to the file
 * @param mode New permissions mode
 * @return 0 on success, -1 on failure
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _chmod, (const char* path, int mode))
{
    if (!is_initialized() || path == NULL)
    {
        DMOD_LOG_ERROR("DMVFS is not initialized or path is NULL\n");
        return -1;
    }

    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }

    const char* abs_path = to_absolute_path(path);
    if (!abs_path)
    {
        DMOD_LOG_ERROR("Failed to resolve absolute path for '%s'\n", path);
        unlock_mutex();
        return -1;
    }

    mount_point_t* mp_entry = get_mount_point_for_path(abs_path);
    if (!mp_entry)
    {
        DMOD_LOG_ERROR("No mount point found for path '%s'\n", abs_path);
        Dmod_Free((void*)abs_path);
        unlock_mutex();
        return -1;
    }

    dmod_dmfsi_chmod_t chmod_func = (dmod_dmfsi_chmod_t)get_fs_function(mp_entry, FS_OP_CHMOD);

    if (!chmod_func)
    {
        DMOD_LOG_ERROR("File system does not support chmod for path '%s'\n", abs_path);
        Dmod_Free((void*)abs_path);
        unlock_mutex();
        return -1;
    }

    dmfsi_context_t mount_context = mp_entry->mount_context;
    const char* fs_path = get_fs_path(abs_path, mp_entry);
    mount_point_acquire(mp_entry);
    unlock_mutex();

    int result = chmod_func(mount_context, fs_path, mode);
    Dmod_Free((void*)abs_path);
    mount_point_release(mp_entry);

    if (result != 0)
    {
        DMOD_LOG_ERROR("Failed to change permissions for '%s'\n", path);
        return -1;
    }

    DMOD_LOG_VERBOSE("Permissions for '%s' changed successfully\n", path);
    return 0;
}
/**
 * @brief Update the access and modification times of a file in DMVFS
 *
 * This function updates the access and modification times of a file
 * at the specified path. It resolves the mount point for the file
 * and invokes the file system's utime function.
 *
 * @param path Path to the file
 * @param atime New access time (UNIX timestamp)
 * @param mtime New modification time (UNIX timestamp)
 * @return 0 on success, -1 on failure
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _utime, (const char* path, uint32_t atime, uint32_t mtime))
{
    if (!is_initialized() || path == NULL)
    {
        DMOD_LOG_ERROR("DMVFS is not initialized or path is NULL\n");
        return -1;
    }

    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }

    const char* abs_path = to_absolute_path(path);
    if (!abs_path)
    {
        DMOD_LOG_ERROR("Failed to resolve absolute path for '%s'\n", path);
        unlock_mutex();
        return -1;
    }

    mount_point_t* mp_entry = get_mount_point_for_path(abs_path);
    if (!mp_entry)
    {
        DMOD_LOG_ERROR("No mount point found for path '%s'\n", abs_path);
        Dmod_Free((void*)abs_path);
        unlock_mutex();
        return -1;
    }

    dmod_dmfsi_utime_t utime_func = (dmod_dmfsi_utime_t)get_fs_function(mp_entry, FS_OP_UTIME);

    if (!utime_func)
    {
        DMOD_LOG_ERROR("File system does not support utime for path '%s'\n", abs_path);
        Dmod_Free((void*)abs_path);
        unlock_mutex();
        return -1;
    }

    dmfsi_context_t mount_context = mp_entry->mount_context;
    const char* fs_path = get_fs_path(abs_path, mp_entry);
    mount_point_acquire(mp_entry);
    unlock_mutex();

    int result = utime_func(mount_context, fs_path, atime, mtime);
    Dmod_Free((void*)abs_path);
    mount_point_release(mp_entry);

    if (result != 0)
    {
        DMOD_LOG_ERROR("Failed to update times for '%s'\n", path);
        return -1;
    }

    DMOD_LOG_INFO("Times for '%s' updated successfully\n", path);
    return 0;
}

/**
 * @brief Remove a file in DMVFS
 *
 * This function removes a file at the specified path. It resolves the
 * mount point for the file and invokes the file system's unlink function.
 *
 * @param path Path to the file
 * @return 0 on success, -1 on failure
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _unlink, (const char* path))
{
    if (!is_initialized() || path == NULL)
    {
        DMOD_LOG_ERROR("DMVFS is not initialized or path is NULL\n");
        return -1;
    }

    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }

    const char* abs_path = to_absolute_path(path);
    if (!abs_path)
    {
        DMOD_LOG_ERROR("Failed to resolve absolute path for '%s'\n", path);
        unlock_mutex();
        return -1;
    }

    mount_point_t* mp_entry = get_mount_point_for_path(abs_path);
    if (!mp_entry)
    {
        DMOD_LOG_ERROR("No mount point found for path '%s'\n", abs_path);
        Dmod_Free((void*)abs_path);
        unlock_mutex();
        return -1;
    }

    dmod_dmfsi_unlink_t unlink_func = (dmod_dmfsi_unlink_t)get_fs_function(mp_entry, FS_OP_UNLINK);

    if (!unlink_func)
    {
        DMOD_LOG_ERROR("File system does not support unlink for path '%s'\n", abs_path);
        Dmod_Free((void*)abs_path);
        unlock_mutex();
        return -1;
    }

    dmfsi_context_t mount_context = mp_entry->mount_context;
    const char* fs_path = get_fs_path(abs_path, mp_entry);
    mount_point_acquire(mp_entry);
    unlock_mutex();

    int result = unlink_func(mount_context, fs_path);
    Dmod_Free((void*)abs_path);
    mount_point_release(mp_entry);

    if (result != 0)
    {
        DMOD_LOG_ERROR("Failed to remove file '%s'\n", path);
        return -1;
    }

    DMOD_LOG_VERBOSE("File '%s' removed successfully\n", path);
    return 0;
}

/**
 * @brief Create a directory in DMVFS
 *
 * This function creates a directory at the specified path with the given mode.
 * It resolves the mount point for the directory and invokes the file system's mkdir function.
 *
 * @param path Path to the directory
 * @param mode Permissions mode for the new directory
 * @return 0 on success, -1 on failure
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _mkdir, (const char* path, int mode))
{
    if (!is_initialized() || path == NULL)
    {
        DMOD_LOG_ERROR("DMVFS is not initialized or path is NULL\n");
        return -1;
    }

    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }

    const char* abs_path = to_absolute_path(path);
    if (!abs_path)
    {
        DMOD_LOG_ERROR("Failed to resolve absolute path for '%s'\n", path);
        unlock_mutex();
        return -1;
    }

    mount_point_t* mp_entry = get_mount_point_for_path(abs_path);
    if (!mp_entry)
    {
        DMOD_LOG_ERROR("No mount point found for path '%s'\n", abs_path);
        Dmod_Free((void*)abs_path);
        unlock_mutex();
        return -1;
    }

    dmod_dmfsi_mkdir_t mkdir_func = (dmod_dmfsi_mkdir_t)get_fs_function(mp_entry, FS_OP_MKDIR);

    if (!mkdir_func)
    {
        DMOD_LOG_ERROR("File system does not support mkdir for path '%s'\n", abs_path);
        Dmod_Free((void*)abs_path);
        unlock_mutex();
        return -1;
    }

    dmfsi_context_t mount_context = mp_entry->mount_context;
    const char* fs_path = get_fs_path(abs_path, mp_entry);
    mount_point_acquire(mp_entry);
    unlock_mutex();

    int result = mkdir_func(mount_context, fs_path, mode);
    Dmod_Free((void*)abs_path);
    mount_point_release(mp_entry);

    if (result != 0)
    {
        DMOD_LOG_ERROR("Failed to create directory '%s'\n", path);
        return -1;
    }

    DMOD_LOG_VERBOSE("Directory '%s' created successfully\n", path);
    return 0;
}
/**
 * @brief Remove a directory in DMVFS
 *
 * This function removes a directory at the specified path. It resolves the
 * mount point for the directory and invokes the file system's rmdir function.
 *
 * @param path Path to the directory
 * @return 0 on success, -1 on failure
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _rmdir, (const char* path))
{
    if (!is_initialized() || path == NULL)
    {
        DMOD_LOG_ERROR("DMVFS is not initialized or path is NULL\n");
        return -1;
    }

    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }

    const char* abs_path = to_absolute_path(path);
    if (!abs_path)
    {
        DMOD_LOG_ERROR("Failed to resolve absolute path for '%s'\n", path);
        unlock_mutex();
        return -1;
    }

    mount_point_t* mp_entry = get_mount_point_for_path(abs_path);
    if (!mp_entry)
    {
        DMOD_LOG_ERROR("No mount point found for path '%s'\n", abs_path);
        Dmod_Free((void*)abs_path);
        unlock_mutex();
        return -1;
    }

    dmod_dmfsi_unlink_t rmdir_func = (dmod_dmfsi_unlink_t)get_fs_function(mp_entry, FS_OP_UNLINK);

    if (!rmdir_func)
    {
        DMOD_LOG_ERROR("File system does not support rmdir for path '%s'\n", abs_path);
        Dmod_Free((void*)abs_path);
        unlock_mutex();
        return -1;
    }

    dmfsi_context_t mount_context = mp_entry->mount_context;
    const char* fs_path = get_fs_path(abs_path, mp_entry);
    mount_point_acquire(mp_entry);
    unlock_mutex();

    int result = rmdir_func(mount_context, fs_path);
    Dmod_Free((void*)abs_path);
    mount_point_release(mp_entry);

    if (result != 0)
    {
        DMOD_LOG_ERROR("Failed to remove directory '%s'\n", path);
        return -1;
    }

    DMOD_LOG_VERBOSE("Directory '%s' removed successfully\n", path);
    return 0;
}

/**
 * @brief Change the current working directory in DMVFS
 *
 * This function changes the current working directory to the specified path.
 * It resolves the mount point for the directory and verifies its existence.
 *
 * @param path Path to the new working directory
 * @return 0 on success, -1 on failure
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _chdir, (const char* path))
{
    if (!is_initialized() || path == NULL)
    {
        DMOD_LOG_ERROR("DMVFS is not initialized or path is NULL\n");
        return -1;
    }

    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }

    const char* abs_path = to_absolute_path(path);
    if (!abs_path)
    {
        DMOD_LOG_ERROR("Failed to resolve absolute path for '%s'\n", path);
        unlock_mutex();
        return -1;
    }

    mount_point_t* mp_entry = get_mount_point_for_path(abs_path);
    if (!mp_entry)
    {
        DMOD_LOG_ERROR("No mount point found for path '%s'\n", abs_path);
        Dmod_Free((void*)abs_path);
        unlock_mutex();
        return -1;
    }

    dmod_dmfsi_direxists_t direxists_func = (dmod_dmfsi_direxists_t)get_fs_function(mp_entry, FS_OP_DIREXISTS);

    dmfsi_context_t mount_context = mp_entry->mount_context;
    const char* fs_path = get_fs_path(abs_path, mp_entry);
    mount_point_acquire(mp_entry);
    unlock_mutex();

    bool exists = direxists_func && direxists_func(mount_context, fs_path);
    mount_point_release(mp_entry);

    if (!exists)
    {
        DMOD_LOG_ERROR("Directory '%s' does not exist\n", abs_path);
        Dmod_Free((void*)abs_path);
        return -1;
    }

    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        Dmod_Free((void*)abs_path);
        return -1;
    }

    g_cwd = update_string(g_cwd, abs_path);
    Dmod_Free((void*)abs_path);

    if (!g_cwd)
    {
        DMOD_LOG_ERROR("Failed to update current working directory\n");
        unlock_mutex();
        return -1;
    }

    DMOD_LOG_VERBOSE("Current working directory changed to '%s'\n", g_cwd);
    unlock_mutex();
    return 0;
}

/**
 * @brief Open a directory in DMVFS
 *
 * This function opens a directory at the specified path and returns a directory
 * handle that can be used for reading directory entries.
 *
 * @param dp Pointer to store the directory handle
 * @param path Path to the directory
 * @return 0 on success, -1 on failure
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _opendir, (void** dp, const char* path))
{
    if (!is_initialized() || dp == NULL || path == NULL)
    {
        DMOD_LOG_ERROR("DMVFS is not initialized or invalid arguments to _opendir\n");
        return -1;
    }

    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }

    const char* abs_path = to_absolute_path(path);
    if (!abs_path)
    {
        DMOD_LOG_ERROR("Failed to resolve absolute path for '%s'\n", path);
        unlock_mutex();
        return -1;
    }

    mount_point_t* mp_entry = get_mount_point_for_path(abs_path);
    if (!mp_entry)
    {
        DMOD_LOG_VERBOSE("No mount point found for path '%s'\n", abs_path);
        Dmod_Free((void*)abs_path);
        unlock_mutex();
        return -1;
    }

    dmod_dmfsi_opendir_t opendir_func = (dmod_dmfsi_opendir_t)get_fs_function(mp_entry, FS_OP_OPENDIR);

    if (!opendir_func)
    {
        DMOD_LOG_VERBOSE("File system does not support opendir for path '%s'\n", abs_path);
        Dmod_Free((void*)abs_path);
        unlock_mutex();
        return -1;
    }

    dmfsi_context_t mount_context = mp_entry->mount_context;
    const char* fs_path = get_fs_path(abs_path, mp_entry);
    mount_point_acquire(mp_entry);
    unlock_mutex();

    /* Unlocked: opendir_func() invokes the mounted driver, which shouldn't
     * need to hold up every other task's file I/O to do so. */
    void* dir_handle = NULL;
    int result = opendir_func(mount_context, &dir_handle, fs_path);

    if (result != 0 || dir_handle == NULL)
    {
        DMOD_LOG_VERBOSE("Failed to open directory '%s'\n", path);
        Dmod_Free((void*)abs_path);
        mount_point_release(mp_entry);
        return -1;
    }

    // Create a directory handle wrapper
    dir_handle_t* dir_wrapper = (dir_handle_t*)Dmod_Malloc(sizeof(dir_handle_t));
    if (!dir_wrapper) {
        DMOD_LOG_ERROR("Failed to allocate directory handle wrapper\n");
        // Close the opened directory
        dmod_dmfsi_closedir_t closedir_func = (dmod_dmfsi_closedir_t)get_fs_function(mp_entry, FS_OP_CLOSEDIR);
        if (closedir_func) {
            closedir_func(mount_context, dir_handle);
        }
        Dmod_Free((void*)abs_path);
        mount_point_release(mp_entry);
        return -1;
    }

    // Initialize the wrapper
    dir_wrapper->mount_point = mp_entry;
    dir_wrapper->fs_dir = dir_handle;
    dir_wrapper->abs_path = duplicate_string(abs_path);
    dir_wrapper->fs_exhausted = false;
    dir_wrapper->mount_point_index = -1;
    dir_wrapper->pid = 0;

    Dmod_Free((void*)abs_path);
    mount_point_release(mp_entry);

    if (!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        dmod_dmfsi_closedir_t closedir_func = (dmod_dmfsi_closedir_t)get_fs_function(mp_entry, FS_OP_CLOSEDIR);
        if (closedir_func) {
            closedir_func(mount_context, dir_handle);
        }
        Dmod_Free(dir_wrapper->abs_path);
        Dmod_Free(dir_wrapper);
        return -1;
    }

    // Find a free file entry to track this directory handle
    file_t* free_entry = file_create(mp_entry, dir_wrapper, 0);
    if (free_entry == NULL) {
        DMOD_LOG_ERROR("No free file entries available for directory\n");
        unlock_mutex();
        // Cleanup
        dmod_dmfsi_closedir_t closedir_func = (dmod_dmfsi_closedir_t)get_fs_function(mp_entry, FS_OP_CLOSEDIR);
        if (closedir_func) {
            closedir_func(mount_context, dir_handle);
        }
        Dmod_Free(dir_wrapper->abs_path);
        Dmod_Free(dir_wrapper);
        return -1;
    }

    *dp = free_entry;
    DMOD_LOG_VERBOSE("Directory '%s' opened successfully\n", path);
    unlock_mutex();
    return 0;
}
/**
 * @brief Read the next directory entry in DMVFS
 *
 * This function reads the next directory entry from an open directory handle.
 * It invokes the file system's readdir function to retrieve the directory entry.
 *
 * @param dp Pointer to the directory handle
 * @param entry Pointer to a structure to store the directory entry
 * @return 0 on success, -1 on failure or end of directory
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _readdir, (void* dp, dmfsi_dir_entry_t* entry))
{
    if (!is_initialized() || dp == NULL || entry == NULL)
    {
        DMOD_LOG_ERROR("DMVFS is not initialized or invalid arguments to _readdir\n");
        return -1;
    }

    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }

    file_t* dir_entry = (file_t*)dp;

    if (!file_is_valid(dir_entry))
    {
        DMOD_LOG_ERROR("Invalid directory handle\n");
        unlock_mutex();
        return -1;
    }

    // Get the directory wrapper
    dir_handle_t* dir_wrapper = (dir_handle_t*)dir_entry->fs_file;

    // First, try to read from the underlying filesystem
    if (!dir_wrapper->fs_exhausted)
    {
        dmod_dmfsi_readdir_t readdir_func = (dmod_dmfsi_readdir_t)get_fs_function(dir_entry->mount_point, FS_OP_READDIR);

        if (!readdir_func)
        {
            DMOD_LOG_ERROR("File system does not support readdir\n");
            unlock_mutex();
            return -1;
        }

        dmfsi_context_t mount_context = dir_entry->mount_point->mount_context;
        void* fs_dir = dir_wrapper->fs_dir;
        file_acquire(dir_entry);
        unlock_mutex();

        int result = readdir_func(mount_context, fs_dir, entry);

        file_release(dir_entry);

        if (result == 0)
        {
            // Successfully read an entry from the filesystem
            return 0;
        }

        if(!lock_mutex())
        {
            DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
            return -1;
        }

        // Filesystem has no more entries, mark as exhausted
        dir_wrapper->fs_exhausted = true;
        dir_wrapper->mount_point_index = 0; // Start injecting mount points
    }

    // Now inject mount point entries
    // Find the next child mount point to inject
    for (int i = dir_wrapper->mount_point_index; i < g_max_mount_points; i++)
    {
        if (g_mount_points[i].mount_point != NULL &&
            is_direct_child_mount(dir_wrapper->abs_path, g_mount_points[i].mount_point))
        {
            // Found a mount point to inject
            char mount_name[sizeof(entry->name)];
            get_basename(g_mount_points[i].mount_point, mount_name, sizeof(mount_name));
            
            // Fill in the directory entry
            strncpy(entry->name, mount_name, sizeof(entry->name) - 1);
            entry->name[sizeof(entry->name) - 1] = '\0';
            entry->size = 0;
            entry->attr = DMFSI_ATTR_DIRECTORY;
            entry->time = 0;
            
            // Move to the next index
            dir_wrapper->mount_point_index = i + 1;
            
            DMOD_LOG_VERBOSE("Injected mount point '%s' into directory listing\n", mount_name);
            unlock_mutex();
            return 0;
        }
    }

    // No more entries (neither from FS nor from mount points)
    DMOD_LOG_VERBOSE("End of directory\n");
    unlock_mutex();
    return -1;
}
/**
 * @brief Close an open directory in DMVFS
 *
 * This function closes a directory that was previously opened in DMVFS.
 * It invokes the file system's closedir function and releases the directory handle.
 *
 * @param dp Pointer to the directory handle
 * @return 0 on success, -1 on failure
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _closedir, (void* dp))
{
    if (!is_initialized() || dp == NULL)
    {
        DMOD_LOG_ERROR("DMVFS is not initialized or invalid directory handle\n");
        return -1;
    }

    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }

    file_t* dir_entry = (file_t*)dp;

    if (!file_is_valid(dir_entry))
    {
        DMOD_LOG_ERROR("Invalid directory handle\n");
        unlock_mutex();
        return -1;
    }

    if (dir_entry->busy_count > 0)
    {
        DMOD_LOG_ERROR("Directory handle is in use by another operation, cannot close\n");
        unlock_mutex();
        return -1;
    }

    // Get the directory wrapper
    dir_handle_t* dir_wrapper = (dir_handle_t*)dir_entry->fs_file;

    dmod_dmfsi_closedir_t closedir_func = (dmod_dmfsi_closedir_t)get_fs_function(dir_entry->mount_point, FS_OP_CLOSEDIR);

    if (!closedir_func)
    {
        DMOD_LOG_ERROR("File system does not support closedir\n");
        unlock_mutex();
        return -1;
    }

    // Clear the slot before releasing the lock, same reasoning as _fclose().
    dmfsi_context_t mount_context = dir_entry->mount_point->mount_context;
    file_destroy(dir_entry);
    unlock_mutex();

    // Close the underlying filesystem directory
    int result = closedir_func(mount_context, dir_wrapper->fs_dir);

    // Free the wrapper resources even if close failed
    if (dir_wrapper->abs_path) {
        Dmod_Free(dir_wrapper->abs_path);
    }
    Dmod_Free(dir_wrapper);

    if (result != 0)
    {
        DMOD_LOG_ERROR("Failed to close directory in underlying filesystem\n");
        return -1;
    }

    DMOD_LOG_VERBOSE("Directory closed successfully\n");
    return 0;
}
/**
 * @brief Check if a directory exists in DMVFS
 *
 * This function checks if a directory exists at the specified path.
 * It resolves the mount point for the directory and invokes the file system's direxists function.
 *
 * @param path Path to the directory
 * @return 1 if the directory exists, 0 if it does not exist, -1 on error
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _direxists, (const char* path))
{
    if (!is_initialized() || path == NULL)
    {
        DMOD_LOG_ERROR("DMVFS is not initialized or path is NULL\n");
        return -1;
    }

    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }

    char* abs_path = to_absolute_path(path);
    if (!abs_path)
    {
        DMOD_LOG_ERROR("Failed to resolve absolute path for '%s'\n", path);
        unlock_mutex();
        return -1;
    }

    mount_point_t* mp_entry = get_mount_point_for_path(abs_path);
    if (!mp_entry)
    {
        DMOD_LOG_ERROR("No mount point found for path '%s'\n", abs_path);
        Dmod_Free((void*)abs_path);
        unlock_mutex();
        return -1;
    }

    dmod_dmfsi_direxists_t direxists_func = (dmod_dmfsi_direxists_t)get_fs_function(mp_entry, FS_OP_DIREXISTS);

    if (!direxists_func)
    {
        DMOD_LOG_ERROR("File system does not support direxists for path '%s'\n", abs_path);
        Dmod_Free((void*)abs_path);
        unlock_mutex();
        return -1;
    }

    dmfsi_context_t mount_context = mp_entry->mount_context;
    const char* fs_path = get_fs_path(abs_path, mp_entry);
    mount_point_acquire(mp_entry);
    unlock_mutex();

    int result = direxists_func(mount_context, fs_path);
    Dmod_Free((void*)abs_path);
    mount_point_release(mp_entry);

    return result;
}

/**
 * @brief Get the current working directory in DMVFS
 *
 * This function retrieves the current working directory and copies it to the provided buffer.
 *
 * @param buffer Buffer to store the current working directory
 * @param size Size of the buffer
 * @return 0 on success, -1 on failure (e.g., buffer too small or DMVFS not initialized)
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _getcwd, (char* buffer, size_t size))
{
    if (!is_initialized() || buffer == NULL || size == 0)
    {
        DMOD_LOG_ERROR("DMVFS is not initialized or invalid arguments to _getcwd\n");
        return -1;
    }

    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }

    if (strlen(g_cwd) + 1 > size)
    {
        DMOD_LOG_ERROR("Buffer too small for current working directory\n");
        unlock_mutex();
        return -1;
    }

    strcpy(buffer, g_cwd);
    unlock_mutex();
    return 0;
}

/**
 * @brief Get the current process working directory in DMVFS
 *
 * This function retrieves the current process working directory (PWD) and copies it to the provided buffer.
 *
 * @param buffer Buffer to store the current process working directory
 * @param size Size of the buffer
 * @return 0 on success, -1 on failure (e.g., buffer too small or DMVFS not initialized)
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _getpwd, (char* buffer, size_t size))
{
    if (!is_initialized() || buffer == NULL || size == 0)
    {
        DMOD_LOG_ERROR("DMVFS is not initialized or invalid arguments to _getpwd\n");
        return -1;
    }

    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }

    if (strlen(g_pwd) + 1 > size)
    {
        DMOD_LOG_ERROR("Buffer too small for process working directory\n");
        unlock_mutex();
        return -1;
    }

    strcpy(buffer, g_pwd);
    unlock_mutex();
    return 0;
}

/**
 * @brief Set the current process working directory in DMVFS
 *
 * This function sets the current process working directory (PWD) to the specified path.
 *
 * @param path Path to set as the process working directory
 * @return 0 on success, -1 on failure (e.g., DMVFS not initialized or path is NULL)
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _setpwd, (const char* path))
{
    if (!is_initialized() || path == NULL)
    {
        DMOD_LOG_ERROR("DMVFS is not initialized or path is NULL\n");
        return -1;
    }

    if(!lock_mutex())
    {
        DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
        return -1;
    }

    char* new_pwd = update_string(g_pwd, path);
    if (new_pwd == NULL)
    {
        DMOD_LOG_ERROR("Failed to update process working directory\n");
        unlock_mutex();
        return -1;
    }

    g_pwd = new_pwd;
    DMOD_LOG_VERBOSE("Process working directory set to '%s'\n", g_pwd);
    unlock_mutex();
    return 0;
}

/**
 * @brief Convert a relative path to an absolute path
 * 
 * This function converts a given relative path to an absolute path
 * based on the current working directory (CWD). If the input path
 * is already absolute, it simply copies the path to the output buffer.
 * 
 * @param path Input path (relative or absolute)
 * @param abs_path Buffer to store the resulting absolute path
 * @param size Size of the abs_path buffer
 * 
 * @return 0 on success, -1 on failure (e.g., buffer too small or invalid input)
 */
DMOD_INPUT_API_DECLARATION(dmvfs, 1.0, int, _toabs, (const char* path, char* abs_path, size_t size))
{
    if (path == NULL || abs_path == NULL || size == 0)
    {
        DMOD_LOG_ERROR("Invalid arguments to _toabs\n");
        return -1;
    }

    if (path[0] == '/')
    {
        // Path is already absolute
        if (strlen(path) + 1 > size)
        {
            DMOD_LOG_ERROR("Buffer too small for absolute path\n");
            return -1;
        }
        strcpy(abs_path, path);
    }
    else
    {
        // Path is relative, prepend the current working directory
        if (!is_initialized())
        {
            DMOD_LOG_ERROR("DMVFS is not initialized\n");
            return -1;
        }

        if(!lock_mutex())
        {
            DMOD_LOG_ERROR("Failed to lock DMVFS mutex\n");
            return -1;
        }

        if (g_cwd == NULL)
        {
            DMOD_LOG_ERROR("CWD is NULL\n");
            unlock_mutex();
            return -1;
        }

        size_t cwd_len = strlen(g_cwd);
        size_t path_len = strlen(path);

        if (cwd_len + 1 + path_len + 1 > size)
        {
            DMOD_LOG_ERROR("Buffer too small for absolute path\n");
            unlock_mutex();
            return -1;
        }

        strncpy(abs_path, g_cwd, size - 1);
        abs_path[size - 1] = '\0';
        strncat(abs_path, "/", size - strlen(abs_path) - 1);
        strncat(abs_path, path, size - strlen(abs_path) - 1);
        unlock_mutex();
    }

    return 0;
}