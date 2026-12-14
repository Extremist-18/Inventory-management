import os, sys, psycopg2

URL = os.environ.get("DATABASE_URL")
if not URL:
    sys.exit("DATABASE_URL is not set")

NAMES = ("Cement", "Sand", "Steel")

conn = psycopg2.connect(URL)
conn.autocommit = False
cur = conn.cursor()

try:
    cur.execute("SELECT id FROM users WHERE role = 'admin' AND is_active ORDER BY id LIMIT 1")
    row = cur.fetchone()
    if not row:
        sys.exit("No active admin user")
    ADMIN_ID = row[0]
    cur.execute("SELECT set_config('app.user_id', %s, true)", (str(ADMIN_ID),))
    print(f"Acting as admin user id={ADMIN_ID}\n")

    # ---- 1) find target materials ----
    cur.execute("SELECT id, name, unit FROM materials WHERE name = ANY(%s)", (list(NAMES),))
    targets = cur.fetchall()
    if not targets:
        print("No matching materials")
        sys.exit(0)
    ids = [r[0] for r in targets]
    print("Matched:", [(r[0], r[1]) for r in targets])

    # ---- 2) discover every table with FK to materials.id ----
    cur.execute("""
        SELECT tc.table_name, kcu.column_name
        FROM information_schema.table_constraints tc
        JOIN information_schema.key_column_usage kcu
            ON kcu.constraint_name = tc.constraint_name
           AND kcu.table_schema    = tc.table_schema
        JOIN information_schema.constraint_column_usage ccu
            ON ccu.constraint_name = tc.constraint_name
           AND ccu.table_schema    = tc.table_schema
        WHERE tc.constraint_type = 'FOREIGN KEY'
          AND ccu.table_name   = 'materials'
          AND ccu.column_name  = 'id'
          AND tc.table_name   != 'materials'
    """)
    fks = cur.fetchall()
    tables_touched = sorted(set(tbl for tbl, _ in fks))
    print("\nTables to touch:", tables_touched, "\n")

    # ---- 3) preview ----
    total = 0
    for tbl, col in fks:
        cur.execute(f"SELECT count(*) FROM {tbl} WHERE {col} = ANY(%s)", (ids,))
        n = cur.fetchone()[0]
        total += n
        print(f"  {tbl}.{col}: {n} rows")
    print(f"  TOTAL related rows: {total}\n")

    # ---- 4) disable USER triggers on EVERY table we'll touch ----
    for tbl in tables_touched + ["stock_txns"]:
        cur.execute(f"ALTER TABLE {tbl} DISABLE TRIGGER USER")
        print(f"  {tbl}: triggers OFF")
    print()

    # ---- 5) delete children first, materials last ----
    for tbl, col in fks:
        cur.execute(f"DELETE FROM {tbl} WHERE {col} = ANY(%s)", (ids,))
        print(f"{tbl}.{col}  deleted: {cur.rowcount}")

    cur.execute("DELETE FROM materials WHERE id = ANY(%s)", (ids,))
    print(f"materials   deleted: {cur.rowcount}")

    for tbl in tables_touched + ["stock_txns"]:
        cur.execute(f"ALTER TABLE {tbl} ENABLE TRIGGER USER")

    conn.commit()
    print("\nDONE — committed, triggers back ON.")

except Exception as e:
    conn.rollback() 
    print(f"\nROLLED BACK: {e}")
    sys.exit(1)
finally:
    cur.close()
    conn.close()