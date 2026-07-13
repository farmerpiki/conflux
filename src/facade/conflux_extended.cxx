export module conflux.extended;

export import conflux.curated;

#if CONFLUX_SURFACE_HAS_WORK
export import conflux.work;
#endif

#if CONFLUX_SURFACE_HAS_JSON_BOUNDARY
export import conflux.json.boundary;
#endif

#if CONFLUX_SURFACE_HAS_JSON_NATIVE_PROVIDER
export import conflux.json.native_provider;
#endif

#if CONFLUX_SURFACE_HAS_HTTP_APP
export import conflux.http.extended;
#endif
