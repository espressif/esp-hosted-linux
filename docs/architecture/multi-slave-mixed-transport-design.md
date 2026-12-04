# Multi-adapter architecture

The unified Linux module binds any number of supported physical ESP devices,
subject to controller, kernel and system resource limits. Full-duplex SPI,
SPI-HD SIO/DIO/QSPI, SDIO and USB may coexist in arbitrary combinations and
counts. There is no fixed adapter limit, no one-device-per-bus restriction,
and no mutually exclusive FD/HD or HD lane selection. A transport-specific
module has the same multi-device binding semantics within its bus family.

## Ownership

Each physical binding owns one Hosted adapter. The adapter contains its network
interfaces and wiphy, HCI endpoint, IEEE 802.15.4 RCP endpoint, command queues,
firmware capabilities, statistics, recovery budget and runtime policy.

Each transport owns its physical device context, buffers, queues, counters,
IRQ/completion handlers and bus-specific workers. Shared controller resources
remain owned and serialized by the Linux bus subsystem. A controller or
electrical reset shared between devices is a shared physical fault domain.

Every probe allocates a new adapter and every removal releases it. Device
sysfs attributes are removed before their adapter is released. A module-wide
registry exists for management and identity, not packet dispatch.

## Registration and dispatch

The module registers selected transport drivers through a common registration
table. Failure unwinds successful registrations in reverse order. Probe
allocates the adapter and transport context, initializes callback resources,
publishes an immutable backend operation table and context, and only then
opens the transport. SPI-HD and full-duplex SPI share a wire transport ID but
have distinct physical operation tables and diagnostic names.

Transport controls pin the binding while using its context. Packet data
dispatches directly through the adapter; there is no global registry lookup
or global packet lock. The common context-acquisition helper checks the exact backend operation table
and physical context owner; callers still own the context lifetime. The
common TX helper validates declared wire bounds
and command header length. Priority mapping is shared across transports.
Bus-specific DMA, credit and transfer rules remain in the respective drivers.

## Lifecycle and recovery

Firmware BOOT establishes an incarnation. The BOOT decoder and OTA transfer
have dedicated compilation units; recovery and endpoint publication remain
in the common lifecycle core. Runtime reconstruction is committed
only after valid boot metadata and interface publication. An incomplete or
superseded recovery must not revive an older incarnation. Reset attempts and
deadlines belong to the affected adapter. A small bus-slot record preserves an active counted reset across SDIO or USB
re-enumeration, independent of probe order. The record is consumed by the same
transport and bus path within 60 seconds after the reset deadline (or after removal if the watchdog
has already queued the next counted retry). USB additionally matches the device
serial when present and restores the requested radio service and request generation
for that counted restart, not applied state or endpoints. A replacement with a
different serial cannot consume the record. SDIO and USB without a serial
retain only reset accounting; a replacement on the same slot cannot be
distinguished by the bus path alone. No adapter or endpoint survives removal.
SPI and SPI-HD always start a new recovery episode.

Physical removal closes admission and drains pinned control operations.
The bus removal callback disables its IRQs, URBs, workers or threads before
draining adapter RX, BOOT, recovery and raw-throughput work. Only then may it
destroy Linux endpoints or release the physical context. Module exit closes
probe admission, marks all bindings unloading, and unregisters backends.
Graceful firmware deinitialization is best effort on usable SPI/USB bindings.
Orderly SDIO removal of a committed session with a validated base MAC sends
a best-effort CLOSE so a later probe meets a fresh incarnation. Failed probes,
unidentified sessions and duplicate-identity bindings skip CLOSE. A disappeared
function may reject the write.
Command teardown waits a bounded time for in-flight command nodes. A node
still held after that is orphaned together with its pool; each in-use node
pins the pool and adapter allocation. Pool and firmware-incarnation checks
fence late command admission and decoding; transport-only recovery keeps the
incarnation, so its in-flight commands still complete or force a restart; command workqueue retirement is
serialized with scheduling. Linux network-interface, work and callback
lifetime barriers still apply; orphaning does not authorize a caller to
outlive those barriers or permit unloading executable code in use.

Duplicate immutable physical identities are quarantined without deliberately
resetting the winning binding. The board must provide independent physical
ownership, including reset wiring; software cannot identify a duplicate chip
before the initial boot metadata is available.

SPI-HD/QSPI uses a per-device state machine and session nonce. A transport
resync may retain counters only for an unchanged, coherent session with no
ambiguous DMA transaction. Otherwise the host must establish a fresh firmware
incarnation. Firmware advertising the optional peer-restart capability can
be restarted through the existing control register without an EN GPIO. The
host requires a changed stable session nonce and an unopened datapath.
Legacy firmware requires a physical reset to rebind an already-open session.

## Management and compatibility

Physical device sysfs identities distinguish `spi`, `spi_hd`, `sdio` and
`usb`. Wi-Fi, Bluetooth, RCP, OTA, logging and throughput controls are
adapter-qualified. Compatibility module parameters must not silently select
an arbitrary device when several bindings are present. Both unified and standalone modules may bind more than one device, so all
reject insertion-time `ota_file=`. Use the device's `esp_hosted_ota_path`
attribute; the legacy runtime module parameter requires exactly one ready
binding. A queued path is consumed during the next BOOT reconstruction. `clockspeed=` is the shared host-clock ceiling
default; `spi_clockspeed=`, `spi_hd_clockspeed=` and `sdio_clockspeed=`
override it per transport. A binding quarantined for a duplicate physical
identity no longer counts as a live device. RCP file descriptors
and queued completions remain fenced to their original endpoint incarnation.
Per-device management uses sysfs; the historical global debugfs version and
log-level files are retained.

Build `target=hosted` for the unified module; `spi`, `sdio` and `usb`
produce standalone modules. FD and HD share one Linux SPI driver and match
their existing Device Tree compatibles; each binding owns its own context. Do not bind two driver
modules to the same physical device.

## Resource and performance constraints

Keep buffer sizes, queue depth and wire semantics independent of adapter
count. Allocate data-path resources per physical binding, not per packet.
Avoid unnecessary copies, global serialization and transport-specific policy
in the common adapter core. Queue backpressure and recovery must affect only
the binding that owns the queue.

Kernel build compatibility, mixed-transport isolation, simultaneous traffic,
reset/rebind, hot-unplug, module unload, Wi-Fi/HCI/RCP operation and resource
lifetime must be covered by regression and hardware qualification.
