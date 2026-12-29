# Statistics of the NST module

`NstModule::statistics()` (and `TelemetryAggregator::statistics("nst")`)

> Breaking change with the NST rename: every statistic name moved from the
> `zapp.` prefix to `nst.` (`zapp.lib.*` is `nst.lib.*`, `zapp.knobs.*` is
> `nst.knobs.*`, and so on) and the module selector string is `"nst"`, not
> `"zapp"`. Anything that reads these names by string must follow.
returns one flat `std::map<std::string, uint64_t>` snapshot, callable from
any thread. Three sources, three prefixes:

- `nst.<name>`: the module's own `Counters` (lib/include/tal_nst.hpp),
  copied under `mutex_`;
- `nst.knobs.<name>`: the knob core's `nst_knobs::Counters`, present once
  the library is up (`knobCounters()` has a value);
- `nst.lib.<name>`: libnst's own totals (`nst_statistics.h`
  `StatisticsCounter`, pin 5d3df0df), present only when libnst was built
  with `NST_ENABLE_STATISTICS` (pkg-config supplies the define). The worker
  reads `Nst::GetStatisticsCounter` after each `Dispatch` and caches the
  values; `statistics()` returns the cache, so the library is never called
  from a producer or caller thread. `nst.statistics_available` says whether
  this group exists (1/0).

| name | meaning | source |
|---|---|---|
| `nst.registered` | registrations accepted and stored (by hand or at first sight) | module `Counters::registered` |
| `nst.unmapped` | registrations with no catalog row / cap violation | module `Counters::unmapped` |
| `nst.deferred` | registrations of an inactive (deferred) catalog row | module `Counters::deferred` |
| `nst.identity_refused` | registrations with an unusable device identity, and `describeDevice` calls with an empty identity (ignored) | module `Counters::identityRefused` |
| `nst.revision_mismatch` | producer catalog revision (`Definition::revision`, checked once per process at first sight) or installed database revision != this build's | module `Counters::revisionMismatch` |
| `nst.updates` | values queued for the worker | module `Counters::updates` |
| `nst.updates_unregistered` | updates for a key never registered: no definition on the record, or its first-sight registration was refused | module `Counters::updatesUnregistered` |
| `nst.updates_not_ready` | updates while the registration has no library reading (`streamable` false); the latest such value is kept per key and flushed (`pending_flushed`) or discarded (`pending_dropped`; a value that arrived during a send-failure reset is discarded too, the next poll replaces it) | module `Counters::updatesNotReady` |
| `nst.updates_dropped` | queue full, oldest value dropped | module `Counters::updatesDropped` |
| `nst.nan_skipped` | updates with rc != 0 or a non-numeric / NaN value | module `Counters::nanSkipped` |
| `nst.values_added` | `Reading::AddValue` succeeded | module `Counters::valuesAdded` |
| `nst.values_saturated` | values clamped to the sensor type's integer range | module `Counters::valuesSaturated` |
| `nst.values_dropped` | values added, then discarded by a reset after a failed send | module `Counters::valuesDropped` |
| `nst.dispatches` | `Nst::Dispatch` returned true | module `Counters::dispatches` |
| `nst.recoveries` | re-armed by the recovery timer | module `Counters::recoveries` |
| `nst.manifests` | manifest rounds completed: every sensor of every device announced once, in parts (`Device::DispatchSensorManifest`), none refused by the library. One at each activation (switch-on, endpoint change, library active again, recovery) and up to three more 1 s, 3 s and 10 s after it (the repeats for a listener that was not up yet; so an activation adds up to four), one per settled change, and one every 5 min after that. A repeat with no sensor to announce is skipped and not counted. A round stopped by a switch-off, replaced by a fresh one or with a refused part (counted in `nst.failures`) is not counted. Before the module sent the manifest in parts this counted `Nst::DispatchManifest` calls, which were one whole manifest each, so the meaning to a reader is unchanged; the library's own 5 min send was never counted, the module's periodic round is | module `Counters::manifests` |
| `nst.unregistered` | registrations withdrawn | module `Counters::unregistered` |
| `nst.devices` | devices created in the library | module `Counters::devices` |
| `nst.library_registered` | sensors with a live library reading | module `Counters::libraryRegistered` |
| `nst.failures` | library/settings failures of all kinds | module `Counters::failures` |
| `nst.config_applied` | settings applied on the worker | module `Counters::configApplied` |
| `nst.readout_updates` | device read-out recomputed on the worker (`publishReadouts`, after every manifest-changing event: device or sensor registered or removed, detail changed, knob announced or withdrawn, catalog loaded); the module serves no D-Bus object, the producer publishes the read-out it is handed | module `Counters::readoutUpdates` |
| `nst.readout_callbacks` | read-out change callbacks handed to the subscriber's `post` (`onNstDeviceChanged`): one per changed device, the replay on subscribe included | module `Counters::readoutCallbacks` |
| `nst.readout_post_failed` | the subscriber's `post` threw; the device is reported again at the next change | module `Counters::readoutPostFailed` |
| `nst.knobs_registered` | knob registrations accepted | module `Counters::knobsRegistered` |
| `nst.knobs_refused` | knob registrations refused, every reason (the sum of the nine `nst.knobs_refused.<reason>` below; kept for consumers of the old name) | module `Counters::knobsRefused` |
| `nst.knobs_refused.no_apply` | `registerKnob` with an empty `apply` | module `Counters::knobsRefusedNoApply` |
| `nst.knobs_refused.no_post` | `registerKnob` with an empty `post` | module `Counters::knobsRefusedNoPost` |
| `nst.knobs_refused.no_definition` | `registerKnob` with `KnobMeta::definition == nullptr` | module `Counters::knobsRefusedNoDefinition` |
| `nst.knobs_refused.no_catalogue` | knob declared while the catalog is `Unloaded` or `Missing`, or held through a load that found no catalog | module `Counters::knobsRefusedNoCatalogue` |
| `nst.knobs_refused.schema_unknown` | the definition names a schema the catalog does not have (a hand-written definition) | module `Counters::knobsRefusedSchemaUnknown` |
| `nst.knobs_refused.identity_collision` | the identity's 62-bit device id is already held by another identity (`DeviceIdRegistry::claim`) | module `Counters::knobsRefusedIdentityCollision` |
| `nst.knobs_refused.invalid_identity` | knob core: the identity cannot form a locator (`makeLocator` threw) | module `Counters::knobsRefusedInvalidIdentity`, from `nst_knobs::KnobRegistration::InvalidIdentity` |
| `nst.knobs_refused.locator_taken` | knob core: the locator (device, type, index) is behind another key | module `Counters::knobsRefusedLocatorTaken`, from `KnobRegistration::LocatorTaken` |
| `nst.knobs_refused.busy` | knob core: a request is in flight on the old knob of the key, the replacement is refused (also `nst.knobs.refused_busy_registration`) | module `Counters::knobsRefusedBusy`, from `KnobRegistration::Busy` |
| `nst.duplicate_identity` | wire identity already held by another key | module `Counters::duplicateIdentity` |
| `nst.accepted_before_catalogue` | registrations and first-sight records held while the worker read the catalog | module `Counters::acceptedBeforeCatalogue` |
| `nst.updates_no_identity` | records with a definition but an empty identity (device not discovered): dropped before any lookup | module `Counters::updatesNoIdentity` |
| `nst.first_sight_registered` | keys registered by their first record (contract v3) | module `Counters::firstSightRegistered` |
| `nst.rebinds` | keys registered again because the record's identity differed from the bound one (device swap) | module `Counters::rebinds` |
| `nst.knobs_held` | knobs declared without an identity, held by anchor path until the anchor's first record | module `Counters::knobsHeld` |
| `nst.pending_flushed` | values that arrived before the library reading existed and were added once it did (one per key, latest wins) | module `Counters::pendingFlushed` |
| `nst.devices_removed` | `Nst::RemoveDevice` after the last sensor and knob of a device went | module `Counters::devicesRemoved` |
| `nst.detail_updates` | device detail changed by `describeDevice` on a bound device: every bound sensor of the device re-added to the manifest, one debounced manifest | module `Counters::detailUpdates` |
| `nst.devices_described` | `describeDevice` calls taken (non-empty identity); the detail is applied on the worker, at the device's first bind or at once when it is bound | module `Counters::devicesDescribed` |
| `nst.caller_exceptions` | exceptions caught inside a producer-thread call (`updateAggregateTelemetry`, `updateTelemetry`, `describeDevice`, `registerKnob`, `unregisterTelemetry`, `unregisterKnob`); the call returns normally, nothing reaches the producer's loop | module `Counters::callerExceptions` |
| `nst.registrations_refused_permanent` | registrations the library refused for good on the worker (device already bound to another schema, `AddDevice` refused or threw, `AddSensor` threw): counted once per registration, never retried by the recovery timer; a reading not handed back (`AcquireReading` null) is transient and is retried at the doubling backoff | module `Counters::registrationsRefusedPermanent` |
| `nst.batches` | updateAggregateTelemetry calls (batches) seen | module `Counters::batches` |
| `nst.batch_time.le_100us` … `gt_100ms` | histogram of the wall time of one batch on the producer thread (five buckets) | module `Counters::batchTimeBuckets` |
| `nst.batch_time.max_us` | the longest batch so far, microseconds | module `Counters::batchTimeMaxUs` |
| `nst.batch_cpu.le_100us` … `gt_100ms` | the same batches measured in the producer thread's own CPU time (`CLOCK_THREAD_CPUTIME_ID`): the module's own cost; wall above CPU is time preempted inside the call | module `Counters::batchCpuBuckets` |
| `nst.batch_cpu.max_us` | the most CPU time one batch took, microseconds | module `Counters::batchCpuMaxUs` |
| `nst.pending_dropped` | pending values (the latest value seen before the reading existed) discarded because the module was not streaming when the reading came; the next poll supplies a fresh one | module `Counters::pendingDropped` |
| `nst.statistics_available` | 1 if the `nst.lib.*` group exists (libnst built with `NST_ENABLE_STATISTICS`) | module (compile time) |
| `nst.knobs.received` | actuation callbacks entered | knob core `Counters::received` |
| `nst.knobs.applied` | requests that ended `Status::Ok` | knob core `Counters::applied` |
| `nst.knobs.unknown_locator` | requests for a locator with no knob | knob core `Counters::unknownLocator` |
| `nst.knobs.refused_busy` | requests while one was in flight | knob core `Counters::refusedBusy` |
| `nst.knobs.refused_busy_registration` | re-register of a busy knob | knob core `Counters::refusedBusyRegistration` |
| `nst.knobs.post_failed` | producer `LoopPost` threw | knob core `Counters::postFailed` |
| `nst.knobs.timeouts` | Apply did not call done in time | knob core `Counters::timeouts` |
| `nst.knobs.announce_failed` | `Channel::setKnobs` threw | knob core `Counters::announceFailed` |
| `nst.knobs.status.{ok,invalid_value,failed,unsupported,invalid_knob,timeout}` | outcomes per `nst_knobs::Status` | knob core `Counters::perStatus` |
| `nst.lib.packets_sent` | accepted output packets, including manifests | libnst `NST_STATISTICS_PACKETS_SENT` |
| `nst.lib.bytes_sent` | logical bytes in accepted output packets | libnst `NST_STATISTICS_BYTES_SENT` |
| `nst.lib.send_failures` | rejected output submissions | libnst `NST_STATISTICS_SEND_FAILURES` |
| `nst.lib.packets_received` | proxy input payloads (0 for a producer) | libnst `NST_STATISTICS_PACKETS_RECEIVED` |
| `nst.lib.bytes_received` | logical input bytes (0 for a producer) | libnst `NST_STATISTICS_BYTES_RECEIVED` |
| `nst.lib.packets_forwarded` | input packets accepted by the output (proxy) | libnst `NST_STATISTICS_PACKETS_FORWARDED` |
| `nst.lib.async_send_failures` | accepted QUIC sends later canceled or lost | libnst `NST_STATISTICS_ASYNC_SEND_FAILURES` |
| `nst.lib.connection_attempts` | QUIC output connection attempts | libnst `NST_STATISTICS_CONNECTION_ATTEMPTS` |
| `nst.lib.connections_established` | QUIC TLS connections established | libnst `NST_STATISTICS_CONNECTIONS_ESTABLISHED` |
| `nst.lib.connection_failures` | attempts failing before TLS | libnst `NST_STATISTICS_CONNECTION_FAILURES` |
| `nst.lib.connections_closed` | established QUIC connections closed | libnst `NST_STATISTICS_CONNECTIONS_CLOSED` |
| `nst.lib.total_payloads` | payloads delivered to the decoder (proxy/listener) | libnst `NST_STATISTICS_TOTAL_PAYLOADS` |
| `nst.lib.invalid_payloads` | payloads rejected by the decoder | libnst `NST_STATISTICS_INVALID_PAYLOADS` |
| `nst.lib.sensor_payloads` | valid sensor manifest payloads decoded | libnst `NST_STATISTICS_SENSOR_PAYLOADS` |
| `nst.lib.timeseries_payloads` | valid timeseries decoded | libnst `NST_STATISTICS_TIMESERIES_PAYLOADS` |
| `nst.lib.aggregate_payloads` | valid aggregate payloads decoded | libnst `NST_STATISTICS_AGGREGATE_PAYLOADS` |
| `nst.lib.window_reading` | window reading entries decoded | libnst `NST_STATISTICS_WINDOW_READING` |
| `nst.lib.instance_reading` | timeseries with instance readings decoded | libnst `NST_STATISTICS_INSTANCE_READING` |
| `nst.lib.snapshot` | timeseries with a snapshot vector decoded | libnst `NST_STATISTICS_SNAPSHOT` |
| `nst.lib.raw_payloads` | payloads with unrecognized IANA/type pairs | libnst `NST_STATISTICS_RAW_PAYLOADS` |
| `nst.lib.total_datagrams` | received UDP datagrams (listener side) | libnst `NST_STATISTICS_TOTAL_DATAGRAMS` |
| `nst.lib.invalid_datagrams` | UDP datagrams rejected for framing | libnst `NST_STATISTICS_INVALID_DATAGRAMS` |

Unused library counters read zero (nst_statistics.h); for a producer only
the send and connection groups move. Names are stable: a renamed `Counters`
field keeps its `nst.*` name here.
