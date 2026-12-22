import java.sql.Connection;
import java.sql.DriverManager;
import java.sql.PreparedStatement;
import java.sql.ResultSet;
import java.sql.SQLException;
import java.sql.Statement;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeMap;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ThreadLocalRandom;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Committed DML, DDL, statistics, connection churn and cancels together (dev4 tools/concurrency-cubrid).
 *
 * ParallelInject keeps the committed state fixed (its writer always rolls back) and Hermitage uses two rows. This load
 * commits, so that vacuum, B-tree splits and merges, overflow records, checkpoints and the plan cache work under it. It is
 * meant for the instrumented builds (ThreadSanitizer, AddressSanitizer) and for long runs; it needs no expected answers:
 *   transfer  moves an amount between accounts in one transaction and commits or rolls back: sum (bal) never changes
 *   reader    one statement must see that sum — through the heap, a parallel scan, an index and a join — and the same row
 *             count through the heap and through the index of the churn table
 *   churn     inserts, updates and deletes rows of 10 B to 20 KB in committed batches (overflow, vacuum, B-tree SMO)
 *   ddl       on its own table, used by "user" at the same time: create, add and drop column, create index (also ONLINE),
 *             truncate, drop. Statements of "user" may fail because the table changed, not in another way
 *   stats     UPDATE STATISTICS (sampling and fullscan), which drops cached plans
 *   connect   opens a connection, prepares and runs a few statements, and closes it — or leaves the transaction open
 *   cancel    a long query ended by Statement.cancel () or the query timeout, then a check on the same connection
 * A client that makes no progress for ML_STALL seconds (default 180) is reported as stuck.
 *
 * usage: java -cp cubrid_jdbc.jar MixedLoad.java <jdbc url> <seconds> [scale = 1: the number of threads of each role]
 * environment: ML_ROWS accounts (default 60000; parallel scans need over 256 pages), ML_STALL
 * exit: 0 no finding, 1 a finding, 2 setup error.
 */
public class MixedLoad {
    static final int N = Integer.parseInt(System.getenv().getOrDefault("ML_ROWS", "60000"));
    static final long STALL = Long.parseLong(System.getenv().getOrDefault("ML_STALL", "180")) * 1000;
    static final long TOTAL = 1000L * N;
    /** deadlock victims, lock timeouts, interrupts and serializable conflicts are normal under this load */
    static final Set<Integer> NORMAL = Set.of(-72, -73, -74, -75, -76, -4, -966, -1021, -1158, -1150);

    static final Map<String, AtomicLong> count = new ConcurrentHashMap<>();
    static final Map<String, Long> progress = new ConcurrentHashMap<>();
    static final Map<String, String> doing = new ConcurrentHashMap<>();
    static final List<String> findings = Collections.synchronizedList(new ArrayList<>());
    static String url;
    static volatile long end;

    interface Role { void step(Connection c) throws Exception; }

    static void inc(String k) { count.computeIfAbsent(k, x -> new AtomicLong()).incrementAndGet(); }

    static void finding(String s) {
        findings.add(s);
        if (findings.size() <= 200) System.out.println("FINDING " + s);
    }

    static int rnd(int n) { return ThreadLocalRandom.current().nextInt(n); }

    static Connection open() throws SQLException {
        Connection c = DriverManager.getConnection(url);
        c.setAutoCommit(true);
        return c;
    }

    static void sql(Connection c, String q) throws SQLException {
        doing.put(Thread.currentThread().getName(), q);
        try (Statement st = c.createStatement()) { st.execute(q); }
    }

    static long one(Connection c, String q) throws SQLException {
        doing.put(Thread.currentThread().getName(), q);
        try (Statement st = c.createStatement(); ResultSet r = st.executeQuery(q)) { r.next(); return r.getLong(1); }
    }

    static void load(Connection c) throws SQLException {
        sql(c, "drop table if exists acct, churn, evolve");
        sql(c, "create table acct (id int primary key, grp int, bal bigint, pad varchar(200))");
        c.setAutoCommit(false);
        try (PreparedStatement p = c.prepareStatement("insert into acct values (?, ?, 1000, ?)")) {
            for (int i = 1; i <= N; i++) {
                p.setInt(1, i); p.setInt(2, i % 50); p.setString(3, "p".repeat(60 + i % 100)); p.addBatch();
                if (i % 1000 == 0 || i == N) { p.executeBatch(); c.commit(); }
            }
        }
        c.setAutoCommit(true);
        sql(c, "create index i_acct on acct (grp, bal)");
        sql(c, "create table churn (id bigint primary key auto_increment, k int not null, s varchar)");
        sql(c, "create index i_churn on churn (k)");
        sql(c, "update statistics on acct, churn with fullscan");
    }

    static void transfer(Connection c) throws SQLException {
        c.setAutoCommit(false);
        try {
            int a = 1 + rnd(N), b = 1 + rnd(N), amt = 1 + rnd(5);
            sql(c, "update acct set bal = bal - " + amt + " where id = " + a);
            sql(c, "update acct set bal = bal + " + amt + " where id = " + b);
            if (rnd(4) == 0) { c.rollback(); inc("transfer:rollback"); } else { c.commit(); inc("transfer:commit"); }
        } finally {
            try { c.rollback(); } finally { c.setAutoCommit(true); }
        }
    }

    static final String[] SUMS = {
        "select /*+ NO_PARALLEL_SCAN */ sum(bal) from acct",
        "select sum(bal) from acct where length(pad) > 0",
        "select sum(bal) from acct use index (i_acct) where grp >= 0 and bal > -1000000000",
        "select sum(s) from (select grp, sum(bal) s from acct group by grp) t",
        "select /*+ USE_HASH */ sum(a.bal) from acct a, acct b where a.id = b.id"
    };

    static void reader(Connection c) throws SQLException {
        c.setTransactionIsolation(rnd(3) == 0 ? Connection.TRANSACTION_REPEATABLE_READ : Connection.TRANSACTION_READ_COMMITTED);
        if (rnd(3) > 0) {
            int i = rnd(SUMS.length);
            long s = one(c, SUMS[i]);
            inc("reader:sum" + i);
            if (s != TOTAL) finding("sum " + s + " instead of " + TOTAL + ": " + SUMS[i]);
        } else {   // one statement, so both counts read the same snapshot
            long d = one(c, "select (select /*+ NO_PARALLEL_SCAN */ count(*) from churn where length(s) >= 0 or s is null)"
                    + " - (select count(*) from churn use index (i_churn) where k >= 0)");
            inc("reader:count");
            if (d != 0) finding("churn: the heap has " + d + " rows more than the index in one statement");
        }
    }

    static void churn(Connection c) throws SQLException {
        c.setAutoCommit(false);
        try {
            int k = rnd(2000), n = 1 + rnd(30);
            switch (rnd(4)) {
                case 0, 1 -> {
                    doing.put(Thread.currentThread().getName(), "churn insert batch");
                    try (PreparedStatement p = c.prepareStatement("insert into churn (k, s) values (?, ?)")) {
                        for (int i = 0; i < n; i++) {
                            p.setInt(1, rnd(2000)); p.setString(2, "x".repeat(rnd(20) == 0 ? 20000 : 10 + rnd(900))); p.addBatch();
                        }
                        p.executeBatch();
                    }
                }
                case 2 -> sql(c, "update churn set k = mod(k + 7, 2000), s = repeat('y', " + (10 + rnd(rnd(10) == 0 ? 18000 : 1500)) + ") where k = " + k);
                default -> sql(c, "delete from churn where k between " + k + " and " + (k + 60));
            }
            if (rnd(5) == 0) { c.rollback(); inc("churn:rollback"); } else { c.commit(); inc("churn:commit"); }
        } finally {
            try { c.rollback(); } finally { c.setAutoCommit(true); }
        }
    }

    static void ddl(Connection c) throws SQLException {
        String[] q = {
            "create table if not exists evolve (id int, a int, b varchar(100))",
            "insert into evolve (id, a, b) select id, grp, substr(pad, 1, 100) from acct where id <= " + (100 + rnd(3000)),
            "alter table evolve add column c" + rnd(3) + " int default 7",
            "alter table evolve drop column c" + rnd(3),
            "create index i_e" + rnd(3) + " on evolve (a, id)",
            "create index i_e" + rnd(3) + " on evolve (id) with online",
            "drop index i_e" + rnd(3) + " on evolve",
            "truncate table evolve",
            "drop table if exists evolve"
        };
        int i = rnd(q.length + 6);   // creating and filling come up more often than dropping
        try {
            sql(c, q[i < q.length ? i : i % 2]);
            inc("ddl:ok");
        } catch (SQLException e) {
            if (e.getErrorCode() == 0 && c.isClosed()) throw e;
            inc("ddl:err" + e.getErrorCode());
        }
    }

    static void user(Connection c) throws SQLException {
        try {
            one(c, rnd(2) == 0 ? "select count(*) from evolve where a = " + rnd(50) : "select count(*) from evolve e, acct a where e.id = a.id");
            inc("user:ok");
        } catch (SQLException e) {   // the table or its columns are gone: any semantic error is expected here
            inc("user:err" + e.getErrorCode());
            lost(c, e);
        }
    }

    static void stats(Connection c) throws Exception {
        sql(c, "update statistics on " + (rnd(2) == 0 ? "acct" : "churn") + (rnd(2) == 0 ? " with fullscan" : ""));
        inc("stats");
        Thread.sleep(500 + rnd(1500));
    }

    static void connect(Connection ignored) throws SQLException {
        Connection c = open();
        try {
            c.setAutoCommit(false);
            for (int i = 0; i < 1 + rnd(4); i++) {   // a new text each time: compiles, and evicts cached plans
                doing.put(Thread.currentThread().getName(), "connect: prepared select");
                try (PreparedStatement p = c.prepareStatement("select count(*) + " + rnd(100000) + " from acct where grp = ? and id > ?")) {
                    p.setInt(1, rnd(50)); p.setInt(2, rnd(N));
                    try (ResultSet r = p.executeQuery()) { r.next(); }
                }
            }
            sql(c, "update acct set bal = bal where id = " + (1 + rnd(N)));
            if (rnd(2) == 0) c.commit();   // otherwise the close leaves the transaction to the CAS
            inc("connect");
        } finally {
            c.close();
        }
    }

    static void cancel(Connection c) throws Exception {
        String heavy = "select /*+ USE_HASH */ count(*), sum(a.bal + b.bal) from acct a, acct b where a.grp = b.grp and a.id < 20000";
        try (Statement st = c.createStatement()) {
            boolean byTimeout = rnd(3) == 0;
            Thread t = null;
            if (byTimeout) st.setQueryTimeout(1);
            else {
                long ms = 5 + rnd(1500);
                t = new Thread(() -> { try { Thread.sleep(ms); st.cancel(); } catch (Exception e) { /* it ended first */ } });
                t.start();
            }
            doing.put(Thread.currentThread().getName(), heavy);
            try (ResultSet r = st.executeQuery(heavy)) { r.next(); inc("cancel:completed"); }
            catch (SQLException e) { inc("cancel:err" + e.getErrorCode()); lost(c, e); }
            if (t != null) t.join();
        }
        for (int i = 0; ; i++) {   // a cancel in flight may reach this statement once
            try {
                long s = one(c, SUMS[0]);
                if (s != TOTAL) finding("after a cancel, sum " + s + " instead of " + TOTAL);
                return;
            } catch (SQLException e) {
                if (e.getErrorCode() != -4 || i > 0) throw e;
                inc("cancel:landed-on-next");
            }
        }
    }

    /** the server or the CAS went away: not a normal error of this load */
    static void lost(Connection c, SQLException e) throws SQLException {
        String m = String.valueOf(e.getMessage());
        if (m.contains("communicate with the broker") || m.contains("closed connection") || e.getErrorCode() == -111 || e.getErrorCode() == -224) throw e;
    }

    static Thread start(String name, Role role) {
        Thread t = new Thread(() -> {
            int losses = 0;
            while (System.currentTimeMillis() < end) {
                try (Connection c = open()) {
                    while (System.currentTimeMillis() < end) {
                        progress.put(name, System.currentTimeMillis());
                        try {
                            role.step(c);
                        } catch (SQLException e) {
                            lost(c, e);
                            if (NORMAL.contains(e.getErrorCode())) inc("normal:" + e.getErrorCode());
                            else {
                                inc("unexpected:" + e.getErrorCode());
                                finding(name + " unexpected error " + e.getErrorCode() + " " + String.valueOf(e.getMessage()).split("\n")[0] + " :: " + doing.get(name));
                                if (!c.getAutoCommit()) { c.rollback(); c.setAutoCommit(true); }
                            }
                        }
                    }
                } catch (Exception e) {
                    finding(name + " lost its connection: " + String.valueOf(e.getMessage()).split("\n")[0] + " :: " + doing.get(name));
                    if (++losses > 5) return;
                    try { Thread.sleep(2000); } catch (InterruptedException x) { return; }
                }
            }
            progress.remove(name);
        }, name);
        t.setDaemon(true);
        t.start();
        return t;
    }

    public static void main(String[] args) throws Exception {
        if (args.length < 2) {
            System.err.println("usage: java -cp cubrid_jdbc.jar MixedLoad.java <jdbc url> <seconds> [scale]");
            System.exit(2);
        }
        url = args[0];
        long seconds = Long.parseLong(args[1]);
        int scale = args.length > 2 ? Integer.parseInt(args[2]) : 1;
        Class.forName("cubrid.jdbc.driver.CUBRIDDriver");
        try (Connection c = open()) {
            long t0 = System.nanoTime();
            load(c);
            for (String q : SUMS) if (one(c, q) != TOTAL) { System.err.println("setup: wrong sum from " + q); System.exit(2); }
            System.out.printf("data ready (%.0f s), %d accounts%n", (System.nanoTime() - t0) / 1e9, N);
        }
        end = System.currentTimeMillis() + seconds * 1000;
        List<Thread> ts = new ArrayList<>();
        for (int i = 0; i < scale; i++) {
            for (int j = 0; j < 3; j++) ts.add(start("transfer-" + i + j, MixedLoad::transfer));
            for (int j = 0; j < 2; j++) ts.add(start("reader-" + i + j, MixedLoad::reader));
            for (int j = 0; j < 2; j++) ts.add(start("churn-" + i + j, MixedLoad::churn));
            for (int j = 0; j < 2; j++) ts.add(start("cancel-" + i + j, MixedLoad::cancel));
            ts.add(start("connect-" + i, MixedLoad::connect));
            ts.add(start("user-" + i, MixedLoad::user));
        }
        ts.add(start("ddl", MixedLoad::ddl));
        ts.add(start("stats", MixedLoad::stats));
        Set<String> stuck = ConcurrentHashMap.newKeySet();
        while (ts.stream().anyMatch(Thread::isAlive) && System.currentTimeMillis() < end + STALL) {
            Thread.sleep(2000);
            long now = System.currentTimeMillis();
            progress.forEach((n, t) -> {
                if (now - t > STALL && stuck.add(n)) finding(n + " made no progress for " + STALL / 1000 + " s :: " + doing.get(n));
            });
        }
        for (Thread t : ts) if (t.isAlive() && stuck.add(t.getName())) finding(t.getName() + " did not return after the end :: " + doing.get(t.getName()));
        try (Connection c = open()) {
            for (String q : SUMS) { long s = one(c, q); if (s != TOTAL) finding("final sum " + s + " :: " + q); }
        } catch (SQLException e) {
            finding("final check failed: " + e.getErrorCode() + " " + e.getMessage());
        }
        System.out.println("== counts");
        for (Map.Entry<String, AtomicLong> e : new TreeMap<>(count).entrySet()) System.out.printf("  %-26s %d%n", e.getKey(), e.getValue().get());
        System.out.println(findings.isEmpty() ? "NO FINDING" : findings.size() + " FINDING(S) — see the FINDING lines");
        System.exit(findings.isEmpty() ? 0 : 1);
    }
}
