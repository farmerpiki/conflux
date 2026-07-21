# Server / Framework Gaps

Status: open TODO

This file tracks only remaining gaps that still affect release confidence or
future branches.

## Open

- Deferred: streaming multipart upload API. Raw `http::UploadBody` is
  implemented for application-visible bounded streaming with backpressure and
  `save_to()`. Buffered multipart parsing and `http::Multipart` extractors are
  implemented today; `http::MultipartUpload` remains deferred until a caller
  needs streaming multipart events. Large multipart uploads must not be solved
  by raising `max_body_size` toward unbounded sizes.
- Deferred: HTTP/3 raw upload streaming parity remains a transport conformance
  follow-up. HTTP/1 and HTTP/2 cover raw `UploadBody`; do not mark H3 upload
  streaming complete without protocol-specific parity tests.
