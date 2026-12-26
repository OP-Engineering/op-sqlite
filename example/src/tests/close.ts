import { open } from "@op-engineering/op-sqlite";
import { describe, expect, it } from "@op-engineering/op-test";

// Keeps the last batch reachable so each iteration's allocation replaces it,
// which keeps the garbage collector busy collecting what came before.
let garbage: object[] = [];

describe("Close", () => {
  // #496: close() joins the database's worker thread, and the database is
  // released later, when Hermes' garbage collector collects it on a thread of
  // its own. Once joined, the worker's thread id can be given to that thread,
  // and the WorkerThread destructor used to take it for the worker and throw
  // from the destructor, which aborts the app. A crash here ends the whole run
  // without a result, so this test passing means the app survived it.
  //
  // Do not turn this into a native test run on the host: run directly on
  // macOS, the reproducer crashed macOS itself.
  it("closed databases can be garbage collected on another thread", async () => {
    for (let i = 0; i < 1000; i++) {
      const db = open({ name: "closeGc.sqlite", encryptionKey: "test" });
      await db.execute("SELECT 1");
      db.close();
      // Gives the garbage collector something to do
      garbage = Array.from({ length: 20_000 }, (_, n) => ({ n }));
    }
    garbage = [];

    const db = open({ name: "closeGc.sqlite", encryptionKey: "test" });
    const res = await db.execute("SELECT 1 AS one");
    expect(res.rows[0]!.one).toEqual(1);
    db.delete();
  });
});
