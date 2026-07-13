export module conflux.complete;

export import conflux.extended;

#if CONFLUX_SURFACE_HAS_JSON_FILE
export import conflux.json.file;
#endif

#if CONFLUX_SURFACE_HAS_JSON_REFLECT && !CONFLUX_SURFACE_HAS_JSON_REFLECT_PROVIDER
export import conflux.json.reflect;
#endif

#if CONFLUX_SURFACE_HAS_JSON_REFLECT_PROVIDER
export import conflux.json.reflect_provider;
#endif

#if CONFLUX_SURFACE_HAS_FILE_IO_SYNC
export import conflux.file_io_sync;
#endif

#if CONFLUX_SURFACE_HAS_FILE_MAP
export import conflux.file_map;
#endif

#if CONFLUX_SURFACE_HAS_CRYPTO
export import conflux.crypto;
#endif

#if CONFLUX_SURFACE_HAS_TEMPLATES
export import conflux.templates;
#endif

#if CONFLUX_SURFACE_HAS_TEMPLATES_WATCH
export import conflux.templates.watch;
#endif

#if CONFLUX_SURFACE_HAS_PROCESS
export import conflux.process;
#endif

#if CONFLUX_SURFACE_HAS_DB
export import conflux.pg;
#endif

#if CONFLUX_SURFACE_HAS_URING
export import conflux.uring;
#endif

#if CONFLUX_SURFACE_HAS_WORK_URING_EXECUTOR
export import conflux.work.uring_executor;
#endif

#if CONFLUX_SURFACE_HAS_FILE_IO
export import conflux.file_io;
#endif

#if CONFLUX_SURFACE_HAS_SOCKET_IO
export import conflux.socket_io;
#endif

#if CONFLUX_SURFACE_HAS_DNS
export import conflux.net.dns;
#endif

#if CONFLUX_SURFACE_HAS_DNS_BRIDGE
export import conflux.dns_bridge;
#endif

#if CONFLUX_SURFACE_HAS_FILE_WATCH
export import conflux.file_watch;
#endif

#if CONFLUX_SURFACE_HAS_SMTP
export import conflux.net.smtp;
#endif
