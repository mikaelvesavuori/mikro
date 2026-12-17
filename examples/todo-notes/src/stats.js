// Summary statistics — Object.groupBy doing its one job: bucketing a list
// by a derived key into an object, first-appearance key order.

export function summarize(todos) {
  const byDone = Object.groupBy(todos, (todo) => (todo.done ? "done" : "open"));
  const bySource = Object.groupBy(todos, (todo) => todo.source);
  return {
    total: todos.length,
    open: byDone.open?.length ?? 0,
    done: byDone.done?.length ?? 0,
    bySource: {
      api: bySource.api?.length ?? 0,
      webhook: bySource.webhook?.length ?? 0
    }
  };
}
