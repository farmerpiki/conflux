# Template API

Import `conflux.templates` and link `conflux::template`. The public API lives in
`conflux::templates` and loads templates from one caller-owned directory.

## Environment and loading

```cpp
Environment env{"templates", EnvironmentOptions{
    .extensions = {".html", ".htm", ".txt"},
    .autoescape_html = true,
}};

auto loaded = env.blocking_load_all_checked();
if (!loaded) {
    std::println("{}", loaded.error().format_text());
}
```

`blocking_load_all_checked` and `blocking_reload_all_checked` return
`std::expected<void, TemplateBuildReport>`. Diagnostics identify I/O, parse,
compile, link, and render-check failures with source locations and stable codes.
The throwing `blocking_load_all` and `blocking_reload_all` forms raise
`TemplateBuildError` carrying the same report. `load_all` is the retained
unprefixed spelling for blocking initial load.

Loading builds a complete candidate cache before publication. A failed reload
leaves the previous valid cache available. The render-check overload accepts
`TemplateRenderCheckCase` values and can require coverage for every template or
cap generated output before publishing the candidate cache.

## Rendering and values

`render(name, context)` renders a loaded template. `render_string(source,
context)` parses and renders one uncached inline template. Context overloads
accept JSON text, `conflux::json::NodeRef`, or `TmplValue`. `TmplValue` supports
null, booleans, signed and unsigned integers, floating-point values, strings,
arrays, and ordered object members.

Rendering an unknown named template throws `std::runtime_error`. Invalid JSON
text passed through the string context overload is treated as an empty object;
parse untrusted JSON explicitly when invalid input must be reported.

Loaded templates support expressions, filters, conditionals, loops, includes,
inheritance/blocks, macros, and imports. See
`examples/advanced/template_pages.cxx` for an HTTP integration example.

Macro arguments are evaluated in the caller's scope before parameters are bound.
Defaults can refer to parameters bound earlier in the macro declaration. Filters
on a macro call apply to its rendered result and evaluate their arguments in the
caller's scope.

Ordered comparisons, `sort`, and `min` compare numbers numerically and strings
lexicographically. Signed and unsigned integers retain their precision, including
when compared with floating-point values. Booleans order `false` before `true`,
and two null values compare as equivalent. Other mixed types, arrays, objects,
and NaN values are rejected with `std::runtime_error` when ordering is required.

## Escaping

Loaded `.html` and `.htm` templates HTML-escape expression output by default.
Escaping covers `&`, `<`, `>`, double quotes, and single quotes. The `escape`/`e`
filters are idempotent with the default render step; `raw`/`safe` explicitly opt
one expression out of automatic escaping.

Safety follows the current value through a filter chain. A `default` fallback
uses the fallback expression's safety; selecting a new value does not inherit a
previous escape. Replacements in an escaped value escape unmarked search and
replacement arguments. Repeated `escape` filters do not escape that value again.

Loaded non-HTML templates and `render_string` retain raw expression output.
Set `EnvironmentOptions::autoescape_html` to `false` only when the application
owns all values or performs contextual escaping elsewhere. HTML escaping is
not JavaScript, CSS, URL, or SQL escaping; values embedded in those contexts
still need the corresponding context-specific encoding.
