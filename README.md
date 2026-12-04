# SE HAL Documentation

## Logcat Tag

- Using libSE GP
  - Application tag: `THALES_SE_HAL_GP`
  - LibSE tag:  `THALES_LIBSE_GP`
- Using libSE Legacy
  - Application tag: `THALES_SE_HAL_LEGACY`
  - LibSE tag:  `THALES_LIBSE_LEGACY`
 
## Lock Mechanism
 
To allow Secure Element (SE) updates to be performed without interference from other applications, the SE HAL can be placed in a locked state. While locked, only the SE Update Agent is allowed to access the Secure Element.
 
Once the SE Update Agent has completed the update, the SE HAL is unlocked and becomes available again to all authorized applications.
 
The lock mechanism is controlled through the following Android system properties:
 
- `persist.vendor.sehal.lock`
  - Enables or disables the lock.
  - Value `1`: exclusive access is enforced.
  - Value `0`: the SE HAL is unlocked.
  - When enabled, access to the following operations is restricted:
    - `openBasicChannel`
    - `openLogicalChannel`
    - `transmit`
    - `closeChannel`
    - `reset`
 
- `persist.vendor.sehal.lock_duration`
  - Specifies the lock duration, in seconds, starting from SE HAL initialization.
  - Once the configured duration expires, the lock is automatically ignored, regardless of the value of `persist.vendor.sehal.lock`.
 
- `persist.vendor.sehal.lock_uid`
  - Specifies the UID of the SE Update Agent.
  - Calls originating from this UID bypass the lock restrictions.
 
When the SE HAL is locked, any caller whose UID does not match `persist.vendor.sehal.lock_uid` receives an `IOERROR` for the following operations:
 
- `openBasicChannel`
- `openLogicalChannel`
- `transmit`
- `closeChannel`
- `reset`
 
> **Note**
>
> The lock mechanism is enabled only if all three properties are present and contain valid integer values:
>
> - `persist.vendor.sehal.lock`
> - `persist.vendor.sehal.lock_duration`
> - `persist.vendor.sehal.lock_uid`
 
## Lock Initialization
 
During the first SE HAL initialization (typically during device boot), if the lock mechanism is enabled, the SE HAL is automatically locked for a minimum of 5 seconds. The effective lock duration is determined by the value of `persist.vendor.sehal.lock_duration`, but cannot be shorter than 5 seconds.
 
---
 
## Secure Element API
 
All Secure Element API methods are protected by a `LockGuard` to prevent concurrent access to the Secure Element and ensure thread-safe operation.
 
---
 
## Notification Callback

A notification callback is registered during each `init()` call. Multiple clients
(OMAPI, KeyMint, Weaver, SE Update Agent, etc.) can register independently.

- State notifications are sent to **all registered clients** only when the Secure Element state actually changes. 
  For each process, only the most recently registered callback is used.
- When the SE is already initialized at `init()` time, only the newly registered caller
  is notified, not all existing callers.
- Before dispatching, each registered binder is validated. Dead binders are skipped
  and cleaned up asynchronously.
- Notifications are dispatched asynchronously on a dedicated thread to prevent
  re-entrant calls.

---

## Client application lifecycle monitoring

On each `init()` call, the service registers the client,
associating it with a unique identifier (callerId, PID, UID).

When a client terminates (normally, crash or kill):
- The binder driver triggers a death callback.
- A dedicated thread is spawned to perform cleanup under the API lock, without
  blocking the binder thread.
- If no other entry exists for that PID, all logical channels still open by that
  application are closed automatically.

When the SE HAL service is stopped:
- All remaining open channels are closed.
- All registered callers are released and their binder death links are cleaned up.


