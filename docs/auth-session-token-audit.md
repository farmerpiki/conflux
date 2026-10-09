# Auth Session and Token Audit

Status: implemented for the current JWT/cookie/session-secret surface.

## Scope

This audit covers the auth surfaces that currently create or verify bearer/session material:

- `conflux.net.jwt` for stateless bearer/session tokens.
- `conflux.net.cookie_signing` for tamper-evident cookie values.
- `conflux.net.config` auth secret sources for JWT, cookie, and session secret rotation.
- `conflux.net.csrf` for double-submit CSRF tokens.

There is no server-side session store in the framework yet. Applications that
need opaque sessions should store only a random session id in the cookie, keep
expiry/revocation server-side, and configure `cookie_signing_middleware` with
that name in `required_signed_cookies`. Merely signing the value when it is
created is insufficient: the required-name policy is what prevents a client
from substituting an unsigned value.

## JWT policy

`conflux::http::JwtOptions` defaults to the bounded public-server policy.
`JwtOptions::public_server()` names the same policy explicitly, while
`JwtOptions::compatibility()` opts into tokens without required lifetime claims.
The config-derived `jwt_options_from_config(...)` default is also bounded.

- `verify_exp`: reject expired tokens when `exp` exists.
- `verify_nbf`: reject not-yet-valid tokens when `nbf` exists.
- `require_exp`: reject tokens missing `exp`.
- `require_iat`: reject tokens missing `iat`.
- `require_jti`: reject tokens missing `jti`.
- `clock_skew`: tolerate small clock differences for `exp`/`nbf`.
- `max_token_lifetime`: require `exp` + `iat` and cap `exp - iat`.
- `revoked_jti`: optional lookup hook; returning `true` rejects the token.

Recommended session/bearer-token policy:

```cpp
auto opts = conflux::http::JwtOptions::public_server();
opts.secrets = resolve_secret_rotation(cfg.auth_secrets.jwt, "jwt").value();
opts.require_jti = true;
opts.revoked_jti = [&](std::string_view jti) {
    return revoked_token_store.contains(jti);
};
```

Long-lived refresh tokens should use a different secret/config slot from short-lived access tokens, or a dedicated issuer/audience policy, so rotation and revocation can be scoped independently.

## Expiry

Default-constructed `JwtOptions` and `JwtOptions::public_server()` require
`exp` and `iat` and cap token lifetime at 15 minutes. Protocols that
intentionally accept tokens without those claims must start from
`JwtOptions::compatibility()`. `max_token_lifetime` rejects missing `exp`/`iat`,
rejects negative registered timestamps, rejects `exp < iat`, and caps the token
lifetime even when `exp` is far in the future.

Registered dates are nonnegative integer seconds since the Unix epoch. Zero is
a present date; explicit JSON null and other nonnumeric values are invalid.
Thus `exp: 0` is expired under normal expiration verification and
`iat: 0` counts toward required-claim and lifetime checks. Compatibility mode
permits absent dates but still verifies present expiration and not-before dates;
`verify_exp = false` explicitly disables expiration checking. `JwtClaims` keeps
its existing numeric fields, which contain zero for both absent and epoch dates;
applications needing that distinction can inspect the raw payload.

## Revocation

JWTs are stateless, so revocation requires one of these application-level strategies:

1. Keep short access-token lifetimes and rotate the signing secret when broad invalidation is acceptable.
2. Include `jti` and use `conflux::http::JwtOptions::revoked_jti` for targeted deny-list checks.
3. Use opaque server-side session ids for high-control sessions; sign only the cookie envelope.

`conflux::http::jwt_middleware` now benefits from these policy knobs because it delegates to `conflux::http::jwt_decode(opts)`.

## Secret rotation

JWT and signed-cookie verification accepts the active secret and all configured previous secrets. Signing always uses the active secret. This allows rolling deployment:

1. Add the old active secret to `*_previous_secret`.
2. Configure the new `*_secret` as active.
3. Wait longer than the maximum token/cookie lifetime.
4. Remove the previous secret.

Resolved active and previous values are stored in `conflux::http::SecretBuffer`.
The buffer preserves value-style copying and `std::string_view` access while
explicitly wiping its contents before replacement or destruction. Source
configuration still remains caller-owned; applications should avoid retaining
extra plaintext copies after resolving rotation settings.

## Cookie/session storage

Cookie helpers require the exact, case-sensitive cookie name:
`sign_cookie(name, value, secrets)` and `verify_cookie(name, signed_value, secrets)`.
The unchecked variants take the same name argument before the value.
The wire format remains `value.BASE64URL(HMAC-SHA256(...))`, but authenticated
bytes are `conflux-cookie-v1:` followed by the decimal byte length of the name,
`:` followed by the name bytes, then the value bytes. The length keeps name and
value boundaries unambiguous. Middleware verifies using each incoming cookie's
actual name under both active and previous secrets, preventing a signed
preference value from being replayed as a session cookie.

Existing name-independent signatures are invalid. See the
[cookie name binding migration](migration/cookie-name-binding.md) for the API
change and deployment requirements.

Signed cookies only provide integrity. They do not encrypt contents, enforce expiry by themselves, or provide revocation. Store only low-sensitivity opaque identifiers unless the payload has its own expiry and revocation policy.

Cookie signing should be combined with explicit cookie attributes, usually `Path=/; Secure; HttpOnly; SameSite=Lax` or stricter. CSRF tokens should not be treated as authentication tokens.

## Current non-goals

- No built-in opaque session database.
- No refresh-token table.
- No account/login throttling beyond the current Basic-auth failed-attempt limiter.
- No JWT encryption; HS256 signing only.

Those require application-owned infrastructure or a separately selected
session-store design.
