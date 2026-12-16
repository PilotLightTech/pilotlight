/*
   pl_platform_ext.h
     - platform abstraction APIs (timer, window, file, atomics, network, threads, & virtual memory)
     - backends: win32, x11, macos (cocoa), & null
*/

/*
Index of this file:
// [SECTION] implementation notes
// [SECTION] header mess
// [SECTION] includes
// [SECTION] APIs
// [SECTION] defines
// [SECTION] forward declarations
// [SECTION] public apis
// [SECTION] public api structs
// [SECTION] enums
// [SECTION] structs
*/

//-----------------------------------------------------------------------------
// [SECTION] implementation notes
//-----------------------------------------------------------------------------

/*
    Implementation:
        The provided implementation retrieves the following APIs. Core services
        are included; this lists direct dependencies, not their dependencies.

        * plIOI (v1.x)
        * plMemoryI (v1.x)
*/

//-----------------------------------------------------------------------------
// [SECTION] header mess
//-----------------------------------------------------------------------------

#ifndef PL_PLATFORM_EXT_H
#define PL_PLATFORM_EXT_H

#ifdef __cplusplus
extern "C" {
#endif

//-----------------------------------------------------------------------------
// [SECTION] includes
//-----------------------------------------------------------------------------

#include "pl.inc"
#include <stdint.h>  // uint8_t
#include <stdbool.h> // bool
#include <stddef.h>  // size_t

//-----------------------------------------------------------------------------
// [SECTION] APIs
//-----------------------------------------------------------------------------

#define plTimerI_version         {1, 1, 0}
#define plAtomicsI_version       {2, 0, 0}
#define plFileI_version          {2, 1, 0}
#define plNetworkI_version       {1, 0, 0}
#define plThreadsI_version       {1, 0, 1}
#define plVirtualMemoryI_version {2, 0, 0}
#define plWindowI_version        {2, 2, 0}

//-----------------------------------------------------------------------------
// [SECTION] defines
//-----------------------------------------------------------------------------

#ifndef PL_MAX_PATH_LENGTH
    #define PL_MAX_PATH_LENGTH 1024
#endif

//-----------------------------------------------------------------------------
// [SECTION] forward declarations
//-----------------------------------------------------------------------------

// basic types (windows)
typedef struct _plWindow               plWindow;               // mostly opaque type for windows
typedef struct _plWindowDesc           plWindowDesc;           // description for window creation
typedef struct _plWindowEvent          plWindowEvent;          // window event (see "set_callback")
typedef struct _plFullScreenDesc       plFullScreenDesc;       // full screen options
typedef struct _plWindowCapabilities   plWindowCapabilities;   // window capabilities for various settings
typedef union _plWindowAttributeValue  plWindowAttributeValue; // catch all for windows attributes (basically a variant)
typedef struct _plWindowSurfaceImage   plWindowSurfaceImage;   // represents a drawable surface for the window
typedef struct _plWindowSurfaceDesc    plWindowSurfaceDesc;    // description for creating a window surface
typedef struct _plWindowSurface        plWindowSurface;        // opaque
typedef struct _plWindowIcon           plWindowIcon;           // window icon information
typedef struct _plWindowTitleBarDesc   plWindowTitleBarDesc;   // window title bar information

// basic types (atomics)
typedef struct _plAtomicCounter plAtomicCounter; // opaque type

// basic types (file)
typedef struct _plDirectoryEntry plDirectoryEntry;
typedef struct _plDirectoryInfo  plDirectoryInfo;
typedef struct _plFileStream     plFileStream; // opaque, close before unloading platform

// basic types (network)
typedef struct _plSocket             plSocket;         // opaque type (used by platform backends)
typedef struct _plNetworkAddress     plNetworkAddress; // opaque type (used by platform backends)
typedef struct _plSocketReceiverInfo plSocketReceiverInfo;

// basic types (threads)
typedef struct _plThread            plThread;            // opaque type (used by platform backends)
typedef struct _plMutex             plMutex;             // opaque type (used by platform backends)
typedef struct _plCriticalSection   plCriticalSection;   // opaque type (used by platform backends)
typedef struct _plSemaphore         plSemaphore;         // opaque type (used by platform backends)
typedef struct _plBarrier           plBarrier;           // opaque type (used by platform backends)
typedef struct _plConditionVariable plConditionVariable; // opaque type (used by platform backends)
typedef struct _plThreadKey         plThreadKey;         // opaque type (used by platform backends)

typedef void* (*plThreadProcedure)(void*); // thread procedure signature

// enums (windows)
typedef int plWindowEventType;        // -> enum _plWindowEventType        // Enum: A window event type (PL_WINDOW_EVENT_TYPE_XXX)
typedef int plWindowAttribute;        // -> enum _plWindowAttribute        // Enum: window attribute (PL_WINDOW_ATTRIBUTE_XXX)
typedef int plCursorMode;             // -> enum _plCursorMode             // Enum: window cursor mode (PL_CURSOR_MODE_XXX)
typedef int plFullScreenMode;         // -> enum _plFullScreenMode         // Enum: window full screen mode (PL_FULLSCREEN_MODE_XXX)
typedef int plWindowCapabilityFlags;  // -> enum _plWindowCapabilityFlags  // Flag: window capability flags (PL_WINDOW_CAPABILITY_FLAGS_XXX)
typedef int plWindowResult;           // -> enum _plWindowResult           // Enum: Result returned from window API (PL_WINDOW_RESULT_XXXX)
typedef int plWindowFlags;            // -> enum _plWindowFlags            // Flag: Flags for window creation (PL_WINDOW_FLAG_XXXX)
typedef int plWindowInternalFlags;    // -> enum _plWindowInternalFlags    // Flag: Flags for internal window management
typedef int plWindowSurfaceFormat;    // -> enum _plWindowSurfaceFormat    // Enum: Windows backing surface format (PL_WINDOW_SURFACE_FORMAT_XXXX)
typedef int plWindowPresentationMode; // -> enum _plWindowPresentationMode // Enum: Windows presentation mode (PL_WINDOW_PRESENTATION_MODE_XXXX)

// enums (atomics)
typedef int plAtomicsResult; // -> enum _plAtomicsResult // Enum:

// enums (file)
typedef int plFileResult;         // -> enum _plFileResult // Enum:
typedef int plDirectoryEntryType; // -> enum _plDirectoryEntryType // Enum:
typedef int plFileMode;
typedef int plFileSeekOrigin;

// enums (network)
typedef int plNetworkAddressFlags; // -> enum _plNetworkAddressFlags // Flags:
typedef int plSocketFlags;         // -> enum _plSocketFlags         // Flags:
typedef int plNetworkResult;       // -> enum _plNetworkResult       // Enum:

// enums (thread)
typedef int plThreadResult; // -> enum _plThreadResult // Enum:

// callbacks (windows)
typedef void (*plWindowEventCallback)(const plWindowEvent*, void* userData);

//-----------------------------------------------------------------------------
// [SECTION] public apis
//-----------------------------------------------------------------------------

// extension load/unload (must call directly if not using extension system)
PL_API void pl_load_platform_ext  (plApiRegistryI*, bool reload);
PL_API void pl_unload_platform_ext(plApiRegistryI*, bool reload);

//-----------------------------------------------------------------------------
// [SECTION] public api structs
//-----------------------------------------------------------------------------

typedef struct _plTimerI
{
    double (*get_time)(void);     // seconds since the extension was loaded
    double (*get_raw_time)(void); // seconds from the OS monotonic clock (arbitrary origin)
} plTimerI;

typedef struct _plWindowI
{
    // create/destroy
    plWindowResult              (*create)          (plWindowDesc, plWindow** windowPtrOut);
    void                        (*destroy)         (plWindow*);
    void                        (*show)            (plWindow*);
    const plWindowCapabilities* (*get_capabilities)(void);

    // attributes: SIZE is client-area size; POSITION is outer-window top-left in
    // screen coordinates on Win32. Win32 sizes use client coordinate pixels (subject
    // to the application's DPI awareness). HOVERED is query-only; FOCUSED can only
    // be requested true and the OS may refuse activation. Query capabilities first.
    // Per-window DPI and client-to-screen conversion are not exposed yet.
    bool (*set_attribute) (plWindow*, plWindowAttribute, const plWindowAttributeValue*);
    bool (*get_attribute) (plWindow*, plWindowAttribute, plWindowAttributeValue*);

    // cursor modes
    bool         (*set_cursor_mode)     (plWindow*, plCursorMode);
    plCursorMode (*get_cursor_mode)     (plWindow*);
    bool         (*set_raw_mouse_input) (plWindow*, bool);

    // full screen modes
    bool (*set_fullscreen)(plWindow*, const plFullScreenDesc*);

    // cpu rendering (make sure you create the window with tMode == PL_WINDOW_PRESENTATION_MODE_SOFTWARE)
    plWindowResult (*create_surface)       (plWindow*, const plWindowSurfaceDesc*, plWindowSurface**);
    void           (*destroy_surface)      (plWindowSurface**);
    bool           (*acquire_surface_image)(plWindowSurface*, plWindowSurfaceImage* imageOut);
    void           (*present_surface_image)(plWindowSurface*, uint32_t imageIndex);

    // Resize/close notifications on the event-pump thread (main thread on Cocoa).
    // With a close callback, the caller owns dismissal/destruction; defer destruction
    // until after the callback and release graphics swapchains/surfaces first.
    void                  (*set_callback)(plWindow*, plWindowEventCallback, void* userData);
    plWindowEventCallback (*get_callback)(plWindow*);

    // Copies tightly packed, straight-alpha RGBA8 images; caller may free pixels
    // after return. Supply up to 16 sizes (each dimension 1..256). Count 0 resets
    // to the OS default. Win32/X11: per-window icon. Cocoa: application/Dock icon.
    // Unsupported backends return false. Call on the window/event-pump thread.
    bool (*set_icon)(plWindow*, uint32_t count, const plWindowIcon*);

    // Optional title-bar presentation: Win32 custom frame, Cocoa accessory,
    // or X11 native title text (colors/height ignored with TITLE_BAR_TEXT).
    // NULL restores the native presentation. The descriptor is copied.
    // Query CUSTOM_TITLE_BAR or TITLE_BAR_TEXT. Call on the window thread.
    // Cocoa accessory layout may resize the content through normal resize events.
    bool (*set_title_bar)(plWindow*, const plWindowTitleBarDesc*);

} plWindowI;

typedef struct _plAtomicsI
{

    plAtomicsResult (*create_counter)  (int64_t value, plAtomicCounter** counterPtrOut);
    void            (*destroy_counter) (plAtomicCounter**);
    void            (*store)           (plAtomicCounter*, int64_t value);
    int64_t         (*load)            (plAtomicCounter*);
    bool            (*compare_exchange)(plAtomicCounter*, int64_t expectedValue, int64_t desiredValue);
    int64_t         (*increment)       (plAtomicCounter*);
    int64_t         (*decrement)       (plAtomicCounter*);

} plAtomicsI;

typedef struct _plFileI
{

    // simple file ops
    bool         (*exists)(const char* path);
    plFileResult (*remove)(const char* path);
    plFileResult (*copy)  (const char* source, const char* destination);

    // binary files
    plFileResult (*binary_read) (const char* file, size_t* sizeOut, uint8_t* buffer); // pass NULL for buffer to get size
    plFileResult (*binary_write)(const char* file, size_t, uint8_t* buffer);

    // simple directory ops
    bool         (*directory_exists)(const char* path);
    plFileResult (*create_directory)(const char* path);
    plFileResult (*remove_directory)(const char* path);

    // directory info
    plFileResult (*get_directory_info)    (const char* path, plDirectoryInfo* infoOut);
    void         (*reset_directory_info)  (plDirectoryInfo* info);
    void         (*cleanup_directory_info)(plDirectoryInfo* infoOut);

    // Binary streams. Read/write return bytes transferred, including short reads.
    // Offsets are independent of size_t; seek supports signed relative movement.
    plFileStream* (*open_stream)     (const char* path, plFileMode);
    plFileResult  (*close_stream)    (plFileStream*);
    size_t        (*read_stream)     (plFileStream*, void* buffer, size_t bytes);
    size_t        (*write_stream)    (plFileStream*, const void* buffer, size_t bytes);
    plFileResult  (*seek_stream)     (plFileStream*, int64_t offset, plFileSeekOrigin);
    plFileResult  (*tell_stream)     (plFileStream*, uint64_t* positionOut);
    plFileResult  (*size_stream)     (plFileStream*, uint64_t* sizeOut); // preserves position
    plFileResult  (*flush_stream)    (plFileStream*);
    plFileStream* (*open_temp_stream)(const char* destination, char* pathOut, size_t capacity); // Exclusive temporary file beside destination; caller closes/removes or replaces it.
    plFileResult  (*replace_file)    (const char* source, const char* destination);             // Same-filesystem atomic replacement. Failure preserves the existing destination.

} plFileI;

typedef struct _plNetworkI
{

    // setup/shutdown
    bool (*initialize)(void);
    void (*cleanup)(void);

    // addresses
    plNetworkResult (*create_address) (const char* address, const char* service, plNetworkAddressFlags, plNetworkAddress** addressPtrOut);
    void            (*destroy_address)(plNetworkAddress**);

    // sockets: general
    void            (*create_socket) (plSocketFlags, plSocket** socketPtrOut);
    void            (*destroy_socket)(plSocket**);
    plNetworkResult (*bind_socket)   (plSocket*, plNetworkAddress*);
    
    // sockets: udp usually
    plNetworkResult (*send_socket_data_to) (plSocket*, plNetworkAddress*, const void* data, size_t, size_t* sentPtrSizeOut);
    plNetworkResult (*get_socket_data_from)(plSocket*, void* dataOut, size_t, size_t* receivedSizeOut, plSocketReceiverInfo*);

    // sockets: tcp usually
    plNetworkResult (*select_sockets)  (plSocket** sockets, bool* selectedSockets, uint32_t socketCount, uint32_t timeOutMilliSec);
    plNetworkResult (*connect_socket)  (plSocket*, plNetworkAddress*);
    plNetworkResult (*listen_socket)   (plSocket*);
    plNetworkResult (*accept_socket)   (plSocket*, plSocket** socketPtrOut);
    plNetworkResult (*get_socket_data) (plSocket*, void* dataOut, size_t, size_t* receivedSizeOut);
    plNetworkResult (*send_socket_data)(plSocket*, void* data, size_t, size_t* sentPtrSizeOut);

} plNetworkI;

typedef struct _plThreadsI
{

    // threads
    plThreadResult (*create_thread)            (plThreadProcedure, void* data, plThread** threadPtrOut);
    void           (*destroy_thread)           (plThread** threadPtr);
    void           (*join_thread)              (plThread*);
    uint64_t       (*get_thread_id)            (plThread*);
    void           (*yield_thread)             (void);
    void           (*sleep_thread)             (uint32_t milliSec);
    uint32_t       (*get_hardware_thread_count)(void);
    uint64_t       (*get_current_thread_id)    (void);

    // thread local storage
    plThreadResult (*allocate_thread_local_key) (plThreadKey** keyPtrOut);
    void           (*free_thread_local_key)     (plThreadKey** keyPtr);
    void*          (*allocate_thread_local_data)(plThreadKey*, size_t);
    void           (*free_thread_local_data)    (plThreadKey*, void* data);
    void*          (*get_thread_local_data)     (plThreadKey*);

    // mutexes
    plThreadResult (*create_mutex) (plMutex** mutexPtrOut);
    void           (*destroy_mutex)(plMutex** mutexPtr);
    void           (*lock_mutex)   (plMutex*);
    void           (*unlock_mutex) (plMutex*);

    // critical sections
    plThreadResult (*create_critical_section) (plCriticalSection** criticalSectionPtrOut);
    void           (*destroy_critical_section)(plCriticalSection**);
    void           (*enter_critical_section)  (plCriticalSection*);
    void           (*leave_critical_section)  (plCriticalSection*);

    // semaphores
    plThreadResult (*create_semaphore)     (uint32_t value, plSemaphore** semaphorePtrOut);
    void           (*destroy_semaphore)    (plSemaphore**);
    void           (*wait_on_semaphore)    (plSemaphore*); // blocks until value > 0, then decrements
    bool           (*try_wait_on_semaphore)(plSemaphore*); // non-blocking version; returns true if decremented
    void           (*release_semaphore)    (plSemaphore*); // increments semaphore value

    // barriers
    plThreadResult (*create_barrier) (uint32_t threadCount, plBarrier** barrierPtrOut);
    void           (*destroy_barrier)(plBarrier** barrierPtr);
    void           (*wait_on_barrier)(plBarrier*);

    // condition variables
    plThreadResult (*create_condition_variable)  (plConditionVariable** conditionVariablePtrOut);
    void           (*destroy_condition_variable) (plConditionVariable**);
    void           (*wake_condition_variable)    (plConditionVariable*);
    void           (*wake_all_condition_variable)(plConditionVariable*);
    void           (*sleep_condition_variable)   (plConditionVariable*, plCriticalSection*);

} plThreadsI;

typedef struct _plVirtualMemoryI
{

    // Notes
    //   - Committing memory makes the address range accessible, but physical pages
    //     may not be allocated until the memory is touched.
    //   - Decommitting memory makes the address range inaccessible and allows the
    //     OS to reclaim its physical backing. The virtual address range remains
    //     reserved.
    //   - All addresses and sizes passed to commit/decommit must be page aligned.

    size_t (*get_page_size)(void);                  // returns memory page size
    void*  (*alloc)        (size_t);                // reserves & commits a block of memory. szSize must be a multiple of memory page size.
    void*  (*reserve)      (size_t);                // reserves a block of memory. szSize must be a multiple of memory page size.
    void*  (*commit)       (void* address, size_t); // commits a block of reserved memory. szSize must be a multiple of memory page size.
    void   (*decommit)     (void* address, size_t); // decommits a block of committed memory.
    void   (*free)         (void* address, size_t); // frees a block of previously reserved/committed memory. Must be the starting address returned from "reserve()" or "alloc()"
    
} plVirtualMemoryI;

//-----------------------------------------------------------------------------
// [SECTION] enums
//-----------------------------------------------------------------------------

enum _plWindowResult
{
    PL_WINDOW_RESULT_FAIL    = 0,
    PL_WINDOW_RESULT_SUCCESS = 1
};

enum _plWindowSurfaceFormat
{
    PL_WINDOW_SURFACE_FORMAT_B8G8R8A8_UNORM
};

enum _plWindowPresentationMode
{
    PL_WINDOW_PRESENTATION_MODE_GRAPHICS_API = 0,
    PL_WINDOW_PRESENTATION_MODE_SOFTWARE
};

enum _plWindowFlags
{
    PL_WINDOW_FLAG_NONE = 0,
};

 enum _plWindowEventType
 {

    PL_WINDOW_EVENT_TYPE_NONE = 0,
    PL_WINDOW_EVENT_TYPE_WINDOW_RESIZE,
    PL_WINDOW_EVENT_TYPE_WINDOW_CLOSE,

    // FUTURE

    // PL_WINDOW_EVENT_TYPE_MOUSE_MOVE,
    // PL_WINDOW_EVENT_TYPE_MOUSE_BUTTON,
    // PL_WINDOW_EVENT_TYPE_MOUSE_SCROLL,
    // PL_WINDOW_EVENT_TYPE_KEY,
    // PL_WINDOW_EVENT_TYPE_CHAR,
    // PL_WINDOW_EVENT_TYPE_WINDOW_FOCUS,
 };

  enum _plWindowAttribute
 {
    PL_WINDOW_ATTRIBUTE_SIZE = 0,
    PL_WINDOW_ATTRIBUTE_POSITION,
    PL_WINDOW_ATTRIBUTE_RESIZABLE,
    PL_WINDOW_ATTRIBUTE_DECORATED,
    PL_WINDOW_ATTRIBUTE_TOP_MOST,
    PL_WINDOW_ATTRIBUTE_MINIMIZED,
    PL_WINDOW_ATTRIBUTE_MAXIMIZED,
    PL_WINDOW_ATTRIBUTE_VISIBLE,
    PL_WINDOW_ATTRIBUTE_FOCUSED,
    PL_WINDOW_ATTRIBUTE_HOVERED,
    PL_WINDOW_ATTRIBUTE_SIZE_LIMITS,

    PL_WINDOW_ATTRIBUTE_COUNT
 };

enum _plCursorMode
 {

    PL_CURSOR_MODE_NORMAL = 0,
    PL_CURSOR_MODE_HIDDEN,
    PL_CURSOR_MODE_CAPTURED,
    PL_CURSOR_MODE_DISABLED,
    
    PL_CURSOR_MODE_COUNT
 };

 enum _plFullScreenMode
 {
    PL_FULLSCREEN_MODE_NONE = 0,
    PL_FULLSCREEN_MODE_EXCLUSIVE,
    PL_FULLSCREEN_MODE_BORDERLESS,

    PL_FULLSCREEN_MODE_COUNT
 };

 enum _plWindowCapabilityFlags
 {
    PL_WINDOW_CAPABILITY_FLAGS_NONE             = 0,
    PL_WINDOW_CAPABILITY_FLAGS_RAW_MOUSE_INPUT  = 1 << 0,
    PL_WINDOW_CAPABILITY_FLAGS_WINDOW_ICON      = 1 << 1,
    PL_WINDOW_CAPABILITY_FLAGS_APP_ICON         = 1 << 2,
    PL_WINDOW_CAPABILITY_FLAGS_CUSTOM_TITLE_BAR = 1 << 3,
    PL_WINDOW_CAPABILITY_FLAGS_TITLE_BAR_TEXT   = 1 << 4 // set_title_bar updates native title text only
 };

enum _plAtomicsResult
{
    PL_ATOMICS_RESULT_FAIL    = 0,
    PL_ATOMICS_RESULT_SUCCESS = 1
};

enum _plFileResult
{
    PL_FILE_RESULT_FAIL    = 0,
    PL_FILE_RESULT_SUCCESS = 1,
    
    PL_FILE_DIRECTORY_NOT_EMPTY     = 2,
    PL_FILE_DIRECTORY_ALREADY_EXIST = 3
};

enum _plFileMode
{
    PL_FILE_MODE_READ,
    PL_FILE_MODE_WRITE,        // creates/truncates
    PL_FILE_MODE_APPEND,
    PL_FILE_MODE_READ_WRITE,   // existing file, no truncation
    PL_FILE_MODE_WRITE_READ,   // creates/truncates
    PL_FILE_MODE_APPEND_READ
};

enum _plFileSeekOrigin
{
    PL_FILE_SEEK_START,
    PL_FILE_SEEK_CURRENT,
    PL_FILE_SEEK_END
};

enum _plDirectoryEntryType
{
    PL_DIRECTORY_ENTRY_TYPE_UNKNOWN = 0,
    PL_DIRECTORY_ENTRY_TYPE_DIRECTORY,
    PL_DIRECTORY_ENTRY_TYPE_FILE,
    
    // Linux/MacOS only
    PL_DIRECTORY_ENTRY_TYPE_PIPE,
    PL_DIRECTORY_ENTRY_TYPE_LINK,
    PL_DIRECTORY_ENTRY_TYPE_SOCKET,
    PL_DIRECTORY_ENTRY_TYPE_BLOCK_DEVICE,
    PL_DIRECTORY_ENTRY_TYPE_CHARACTER_DEVICE,
};

enum _plNetworkAddressFlags
{
    PL_NETWORK_ADDRESS_FLAGS_NONE = 0,
    PL_NETWORK_ADDRESS_FLAGS_IPV4 = 1 << 0,
    PL_NETWORK_ADDRESS_FLAGS_IPV6 = 1 << 1,
    PL_NETWORK_ADDRESS_FLAGS_UDP  = 1 << 2,
    PL_NETWORK_ADDRESS_FLAGS_TCP  = 1 << 3,
};

enum _plSocketFlags
{
    PL_SOCKET_FLAGS_NONE         = 0,
    PL_SOCKET_FLAGS_NON_BLOCKING = 1 << 0,
};

enum _plNetworkResult
{
    PL_NETWORK_RESULT_FAIL    = 0,
    PL_NETWORK_RESULT_SUCCESS = 1
};

enum _plThreadResult
{
    PL_THREAD_RESULT_FAIL    = 0,
    PL_THREAD_RESULT_SUCCESS = 1
};

//-----------------------------------------------------------------------------
// [SECTION] structs
//-----------------------------------------------------------------------------

typedef struct _plWindowDesc
{
    plWindowPresentationMode tMode;
    plWindowFlags            tFlags;
    const char*              pcTitle;
    uint32_t                 uWidth;
    uint32_t                 uHeight;
    int                      iXPos;
    int                      iYPos;
    const void*              pNext;
} plWindowDesc;

typedef struct _plWindowIcon
{
    uint32_t       uWidth;
    uint32_t       uHeight;
    const uint8_t* pucPixels;
} plWindowIcon;

typedef struct _plWindowTitleBarDesc
{
    uint32_t uHeight;                  // logical pixels at 96 DPI; 0 = 32, otherwise 24..96
    uint32_t uBackgroundColor;         // colors: 0 = default; otherwise 0xAABBGGRR (PL_COLOR_32_RGBA), alpha ignored
    uint32_t uInactiveBackgroundColor;
    uint32_t uTextColor;
    uint32_t uAccentColor;             // thin window border and title-bar separator
    uint32_t uBrandColor;              // optional short accent below the brand
    uint32_t uStatusColor;             // status dot; 0 = muted teal
    char     acBrand[64];              // optional UTF-8 brand; enables left-aligned breadcrumb layout
    char     acTitle[256];             // optional UTF-8 title override; empty uses window title
    char     acStatus[64];             // optional UTF-8 status; hidden when space is limited
} plWindowTitleBarDesc;

typedef struct _plWindow
{
    void* pUserData;

    // [INTERNAL]
    void*                 _pBackendData;
    plWindowInternalFlags _tInternalFlags;
    uint32_t              _uRequestedWidth;
    uint32_t              _uRequestedHeight;
    int                   _iRequestedMonitor;
    int                   _iXPos;
    int                   _iYPos;
    void*                 _pGraphicsSurface; // native presentation layer, owned by the window
    plWindowEventCallback _tCallback;
    void*                 _pCallbackUserData;
    void*                 _pDecorationData; // owned by platform; icons and custom frame state
} plWindow;

typedef struct _plWindowEvent
{
    plWindowEventType tType;
    plWindow*         ptWindow;
} plWindowEvent;

typedef union _plWindowAttributeValue
{
    bool                            bValue;
    int                             iValue;
    struct { int x, y; }            tiVec2;
    struct { uint32_t x, y; }       tuVec2;
    struct { uint32_t x, y, z, w; } tuVec4;
} plWindowAttributeValue;

typedef struct _plFullScreenDesc
{
    plFullScreenMode tMode;
    int              iMonitor; // -1 = automatic; otherwise a backend-defined monitor index
} plFullScreenDesc;

typedef struct _plWindowCapabilities
{
    plWindowCapabilityFlags  tFlags;
    const plCursorMode*      atCursorModes;
    uint32_t                 uCursorModeCount;
    const plFullScreenMode*  atFullScreenModes;
    uint32_t                 uFullScreenModeCount;
    const plWindowAttribute* atWindowAttributes;
    uint32_t                 uAttributeCount;
} plWindowCapabilities;

typedef struct _plWindowSurfaceImage
{
    uint32_t              uWidth;
    uint32_t              uHeight;
    uint32_t              uRowPitch;
    plWindowSurfaceFormat tFormat;
    void*                 pPixels;
    uint32_t              uImageIndex;
} plWindowSurfaceImage;

typedef struct _plWindowSurfaceDesc
{
    uint32_t              uImageCount; // request 2, platform may choose
    plWindowSurfaceFormat tFormat;
} plWindowSurfaceDesc;

typedef struct _plSocketReceiverInfo
{
    char acAddressBuffer[100];
    char acServiceBuffer[100];
} plSocketReceiverInfo;

typedef struct _plDirectoryEntry
{
    plDirectoryEntryType eType;
    char                 acName[PL_MAX_PATH_LENGTH];
} plDirectoryEntry;

typedef struct _plDirectoryInfo
{
    uint32_t          uFileCount;
    uint32_t          uDirectoryCount;
    uint32_t          uEntryCount;
    plDirectoryEntry* sbtEntries;
} plDirectoryInfo;

#ifdef __cplusplus
}
#endif

#endif // PL_PLATFORM_EXT_H
