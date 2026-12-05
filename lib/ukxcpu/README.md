# Cross-CPU transport: safety and lock ordering

`uk_xcpu_send()` publishes a caller-owned message for an online destination.
The callback can run before the send returns; after a successful send, only
its callback may reclaim the message. There is no delivery or completion
acknowledgment. A user that needs completion, such as a TLB shootdown, must
retain its own generation/epoch acknowledgment and must not reuse frames
until that protocol permits it.

## Lock ordering and interrupt context

- A maskable interrupt and a thread on the same CPU are serialized by disabling
  local interrupts during publication and notification. NMI senders are not
  supported. The ring fast path does not take a lock.
- If a ring is full or its overflow latch is set, the sender takes the target's
  private overflow spinlock with local interrupts disabled. Callers must order
  any locks they hold **outside** this lock. The transport does not acquire a
  caller, allocator, scheduler queue, or paging lock while holding it.
- The consumer detaches the overflow list under the lock and releases the lock
  before calling any callback. Callbacks run on the destination CPU, including
  in IPI context or with interrupts disabled: they must not sleep or schedule.
  Any callback lock must also be acquired IRQ-off by code it can interrupt on
  that CPU, and callback lock orders must not form a cycle with caller locks.
- The xAPIC ICR high/low pair is protected against maskable IRQ interleaving;
  its bounded busy check waits for a preceding local ICR command, not for the
  remote callback. Sending IPIs from NMI handlers is not supported.

## Progress constraints

Only CPUs that have armed a halt are sent the coalesced IPI. Busy CPUs drain at
scheduler entry; an indefinitely non-yielding cooperative thread has no
bounded delivery latency. A destination that is offline cannot receive a
message: the caller is responsible for ensuring the target stays online.

An IPI registration failure prevents transport initialization. A later
platform IPI-send failure after a message was published does not lose the
message: the send has already transferred ownership, the target's pending bit
is durable, and the failing CPU records the owed wake in a producer-private
retry mask. The producer retries the notification at its next scheduler entry
and before it halts (`uk_xcpu_wake_retry()`), so the target does not depend on
a second sender arriving. Independently, a halted target on a multicore image
wakes at its idle-poll bound and drains the durable pending hint, so delivery
latency stays bounded even if every retry were to fail. `notify_failed` and
`notify_recovered` in the transport stats count these events.
