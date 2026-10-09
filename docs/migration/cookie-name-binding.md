# Cookie name binding

Cookie signatures now authenticate the exact, case-sensitive cookie name as
well as the value. This security fix prevents cookies signed with the same
secret from being replayed under a different name, such as a preference cookie
being substituted for a required session cookie.

Pass the cookie name first to every signing and verification helper:

```cpp
auto signed_session = conflux::http::sign_cookie("session", session_id, secrets);
auto session = conflux::http::verify_cookie("session", signed_value, secrets);
```

`sign_cookie_unchecked` and `verify_cookie_unchecked` also require the name
first, followed by the value and secret. The middleware automatically uses the
incoming name. Configure authentication cookie names in
`required_signed_cookies` so unsigned and invalid values are cleared even when
`strip_invalid` is false.

The visible `value.signature` envelope stays the same. HMAC-SHA256 now covers
`conflux-cookie-v1:` + decimal name byte length + `:` + name bytes + value bytes.
There is no legacy verification fallback. Existing name-independent signatures
are invalid, including signatures made with configured previous secrets;
users with signed session cookies must sign in again. Rotation still accepts
name-bound signatures made with previous secrets.

Stop legacy signing deployments before enabling the new verification contract,
or deploy a new secret that legacy signers do not know. A legacy signer using
the same key could sign a chosen value equal to the new authenticated bytes,
allowing its signature to be transferred to a new envelope. Do not retain such
legacy keys as previous secrets while those signers remain available.

Name binding does not authenticate cookie attributes such as Domain or Path,
encrypt values, impose expiry, or provide revocation. Those remain application
policies.
