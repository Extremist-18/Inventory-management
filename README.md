# SiteLedger

Stock, precast RCC and site-attendance tracker for a construction contractor. A C++ REST API on PostgreSQL, with a single-file mobile web app in front.

## What it does

- Tracks materials (cement, sand, aggregate, steel, bricks) per yard or project site
- Precast RCC units: cast in-house (uses cement and other materials) or bought from outside
- Mix recipes: sand, aggregate and steel used per unit cast
- Site-to-site transfers with admin approval, delivery receipts, reorder forecast, stock reports (CSV)
- Daily labour attendance and wage totals
- Admin and supervisor roles; supervisors only see their own sites

## Tech stack

| Layer | Choice |
|---|---|
| API | C++20, libpqxx 8, nlohmann/json |
| Database | PostgreSQL |
| Auth | Argon2id password hashes (libsodium), signed JWTs, server-side session table |
| Frontend | Vanilla JavaScript, one `index.html` |

## Project layout

```
src/            C++ API (main.cpp, handlers/, auth/, http/)
web/            index.html, sw.js, manifest, icons
queries/        schema.sql (tables, triggers, views, seed data)
Dockerfile      builds the API, serves web/ and proxies /api through Caddy
```

## Run locally

```bash
createdb siteledger
psql "$DATABASE_URL" -v admin_hash="$(./build/siteledger hashpw 'YourPassword')" -f queries/schema.sql

cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
set -a; source .env; set +a
./build/siteledger                       # API on :8080

cd web && python3 -m http.server 5500    # app on http://localhost:5500
```

Environment variables:

| Name | Purpose |
|---|---|
| `DATABASE_URL` | PostgreSQL connection string (required) |
| `JWT_SECRET` | Token signing key, at least 32 characters (required) |
| `PORT` | API port, default 8080 |
| `DEMO_MODE` | If set, password resets and switching users off are blocked |

## Design choices

**Append-only ledger.** Stock is never stored as a number that gets overwritten. Every change is a row in `stock_txns` (or `rcc_txns`), and the balance is the sum of those rows, exposed through views. This keeps history intact and makes any balance explainable and auditable.

**Rules live in the database.** Triggers refuse negative stock, allow edits and deletes only within one hour of creation, make production and casting rows immutable, and write every change to `audit_log`. The API checks the same things for friendly error messages, but the data stays correct even if a bug or a script bypasses the API.

**Versioned cement factor.** Bags of cement per RCC unit is stored with an effective date (`bags_for(type, date)`). Changing the factor affects only future production. Each production record also keeps the factor it used, so old numbers never shift.

**Reversal instead of deletion.** Admins undo a production or casting run by adding a reversal record and the opposite ledger rows (units out, materials back in), once per run, with a mandatory reason.

**Safe retries.** Every write from the app carries a client-generated UUID (`client_ref`). On a double tap or a flaky network the server returns the first result instead of saving twice. The database enforces it with a unique index.

**Abuse limits.** Login attempts are rate-limited per IP and per IP plus username. Password hashing is slow by design, so a small gate limits how many hashes run at once to stop the server being overloaded.

**Role-based access.** Supervisors are tied to sites through `user_sites`; every site-scoped endpoint checks it. Stock balances and reports are admin-only.

**Reorder forecast.** Average daily use over the last 14 days gives days of stock left. Compared with each material's lead time and safety days, that gives a RED, AMBER or GREEN status and a suggested order quantity.

**Small, dependency-light frontend.** One HTML file with no framework or build step, so it loads fast on weak site networks. The service worker is network-first with a cache fallback, so updates show up immediately and the app still opens offline.

**Time zone.** Dates and "today" are computed in `Asia/Kolkata`, so the day rolls over at local midnight regardless of where the server runs.

## Demo notes

The sample data (sites, materials, RCC types) is fictional. Setting `DEMO_MODE=1` on a public demo so that visitors cannot change passwords or lock accounts out.

## Upcoming Targets

- Add notification service to update user/admin about the stock once it goes below a certain threshold
