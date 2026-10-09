# HTTP response helpers and Problem metadata

This intentional pre-v1 source break makes authentication challenges explicit
and keeps Problem JSON consistent with changes to its metadata.

`Response::unauthorized` and `http::unauthorized` no longer accept an omitted
challenge. Pass the application's authentication scheme and challenge:

```cpp
auto response = http::unauthorized("Bearer");
auto problem = http::problem::unauthorized("Bearer", "login_required", "sign in");
```

The problem helper now takes the challenge first, followed by code and detail,
and sends `WWW-Authenticate`. These helpers reject empty challenges, challenges
containing only spaces or tabs, and forbidden field controls with
`std::invalid_argument`. They do
not select an authentication scheme for callers. `method_not_allowed()` remains
valid and now sends `Allow` with an empty value when no methods are listed.

Problem response storage, metadata, extension/field collections, and its dirty
serialization state are private. Replace aggregate initialization with a
factory or `http::Problem{status, title, code, detail}`. The constructor uses the
standard HTTP reason phrase for the status, keeps the JSON title separate, and
prepares the JSON body immediately.

| Former access | Current API |
|---|---|
| `problem.code` | `problem.code()`; assign with `problem.code(value)` |
| `problem.type` | `problem.type()`; assign with `problem.type_uri(value)` |
| `problem.title` | `problem.title()`; assign with `problem.title_text(value)` |
| `problem.detail` | `problem.detail()`; assign with `problem.detail_text(value)` |
| `problem.instance` | `problem.instance()`; assign with `problem.instance_uri(value)` |
| `problem.extensions` | `problem.extensions()`; append with `problem.extension(name, value)` |
| `problem.fields` | `problem.fields()`; append with `problem.field(name, detail)` |
| `problem.response.status` | `problem.status()`; assign with `problem.status(value)` |
| `problem.response.headers[name] = value` | `problem.header(name, value)` |
| `problem.response` and `problem.rebuild()` | `problem.response()` for a finalized read-only borrow |
| `std::move(problem.response)` | `std::move(problem).take_response()` |

`status(value)` updates the HTTP status and standard reason phrase. JSON title
changes remain explicit through `title_text`. Metadata getters support const
observation and return borrowed views or spans. `response()` requires a mutable
Problem because it may finalize pending serialization; it returns `Response const&`.
Do not retain a borrowed view after its owner or underlying storage changes.
After any Problem mutation, reacquire `response()` before observing the
Response; earlier borrowed observations are only valid until the next mutation.
Reacquire response and body borrows after metadata changes so pending
serialization is finalized before observation.

```cpp
auto problem = http::problem::bad_request("invalid_item", "name is required");
auto &updated = problem.status(422).title_text("Invalid item").field("name", "required");
auto const &response = updated.response();
auto code = std::as_const(updated).code();
auto owned_response = std::move(updated).take_response();
```

Consumption through `http::into_response` still works for Problem and
`http::Result<T>`. It finalizes through `take_response()` and transfers response
storage. Unchanged factory responses retain their prepared serialization;
metadata setters mark it dirty without serializing each intermediate change.
