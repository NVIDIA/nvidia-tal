# nvidia-tal NST module

NST (NVIDIA Streaming Telemetry) is the product formerly named Zapp; the
module, its API and the D-Bus names carried the old name until the rename.

This README describes the change that adds the module, for the author of a
producer daemon and for whoever builds, configures or debugs it. Every behavioral statement carries a pointer into the code
(`file:line` or a function name) or the name of a test. Line numbers are
those of the change at commit 2480e769.

The reasoning behind the rules is in the NST producer binding design
document (`ZAPP_PRODUCER_BINDING_DESIGN`, written under the former Zapp
name, kept with the NST program
documents, outside this repository); the README states the rule itself
every time.

## Purpose

The module (`lib/nst`, class `NstModule` in `lib/include/tal_nst.hpp`)
turns the telemetry a producer daemon already feeds into nvidia-tal into a
NST stream, and exposes the writable values the producer offers as NST
actuation knobs. It never reads D-Bus on the producer thread and never
blocks the producer's loop: the producer-side calls touch in-memory tables
under one mutex and post to a worker thread (`tal_nst.hpp:75-102`,
`updateRecord` at `nst_module.cpp:1160`). It serves nothing on D-Bus:
the device read-out is a read API, and the producer publishes it on its
own tree ("Device read-out"). It depends on libnst (the
transport and the schema database loader) and on the catalog
(`../../catalogue`, compiled at build time into a schema database and a
constants header). A producer daemon sets two fields on each record it
already feeds (`common/utills.hpp:49,65`), calls `describeDevice` when it
holds the device's Redfish facts, and calls `registerKnob` for each
writable value. On VR, nsmd (GPU, SMA, processor module) and pldmd (CPU)
are the producers; the module is built into nvidia-tal when libnst and
flatc are found (option `nst`, default `auto`; `-Dnst=enabled` makes
their absence an error, the platform recipe sets it explicitly;
`meson_options.txt:40-45`).

## Glossary

- **Producer**: a daemon that polls devices and feeds values into nvidia-tal
  through `TelemetryAggregator::updateAggregateTelemetry`. It owns device
  discovery, polling and device facts.
- **Identity**: an opaque, stable, per-device text the producer owns (on
  VR: the device position text, `GPU_0`, `CPU_1`). The module hashes it,
  never parses it.
- **URN** (DeviceURN): the UUIDv8 that names a device on the NST wire. It
  packs the IANA number 5703, the schema id and the low 62 bits of
  SHA-256(identity) (`nst_identity.hpp:29-41`, `deviceIdFromUuid` at
  `nst_identity.cpp:15-31`).
- **Locator** (DeviceLocator): the address of a knob on the actuation
  channel: 16 UUID bytes derived from the identity plus an index the module
  always omits (`nst_knobs.hpp:131-140`, `kLocatorIndexOmitted` at
  `tal_nst.hpp:72`).
- **Manifest**: the libnst message that lists the sensors of a device
  with its `DeviceDetail` (type, id, model name, serial). The module sends
  it in parts, one device at a time (`workerManifestStep`,
  `nst_module.cpp`); see "Manifest timing".
- **Round**: one pass over every device that announces each of its sensors
  once, in parts of at most `kManifestChunkSensors` entries.
- **Knob**: a writable value the producer exposes (a power limit) that the
  NST controller may set; the module runs the producer's setter on the
  producer's own loop (`nst_knobs.hpp:36-39`).
- **First sight**: the first record of a (path, interface, property) key
  that carries both a definition and an identity. It registers the device
  and the sensor; no separate call exists (`registerRecordLocked`
  `nst_module.cpp:1083`).
- **Held**: a knob declared with an empty identity, kept by its anchor path
  until a record of that path carries one (`registerKnob`
  `nst_module.cpp:2686-2706`).
- **Suspended**: streaming stopped after 10 consecutive send failures,
  waiting for the recovery timer (`failure` `nst_module.cpp:2940-2954`).
- **Re-arm**: leaving the suspended state: counters cleared, lost readings
  re-acquired, manifest sent again (`rearm` `nst_module.cpp:2547`).
- **Settle**: the 1 s debounce after a manifest-changing event before one
  manifest round goes out (`kManifestDebounce` in `tal_nst.hpp`,
  `Worker::armManifest` in `nst_module.cpp`).

## Architecture

```
 producer daemon (nsmd, pldmd)                                   BMC / collector
 ───────────────────────────────                                 ───────────────
 poll loop ──updateAggregateTelemetry──▶ TelemetryAggregator
                                            │  per record: updateRecord
                                            ▼  (producer thread, mutex_)
                                        NstModule registry + value queue
                                            │  eventfd wake (queueMutex_)
                                            ▼
                                        NstModule worker thread
                                        (sd_event loop, timers, settings read,
                                         read-out diff -> producer's post)
                                            │  AddDevice / AddSensor / AddValue /
                                            │  Dispatch / DispatchSensorManifest / SetConfig
                                            ▼
                                          libnst ──udp://host:port──▶ NST gateway ──▶ collector
                                            ▲                              (nst-gateway-openbmc)
                                            │  tcp://host:port  (actuation channel)
                                        libnst actuation thread
                                            │  onRequest: look up knob, post to the
                                            │  producer's loop, wait <= 10 s
                                            ▼
 setter (producer loop) ◀──LoopPost──── nst_knobs::KnobRegistry
      │ done(status)
      └───────────────────────────────▶ frees the knob, status to the controller
```

Three threads touch the module:

| thread | what it does | code |
|---|---|---|
| producer thread (the daemon's loop) | `updateRecord` per record: registry lookup, first-sight registration (catalog lookup, SHA-256, map inserts), rebind, queue push; `describeDevice`, `registerKnob`, `unregister*` copy their inputs and post one job. No D-Bus, no file I/O, no libnst call except the in-memory `SchemaDatabase::FindSensor` at first sight (`nst_module.cpp:627`). Log lines composed under the lock are written after it (`DeferredLogs`, `emitLogs` `:544`). | `tal_nst.hpp:85-93`, `updateRecord :1160-1284`, `contained :783` |
| module worker thread | owns the libnst instance and every call on it, the catalog read, the settings read and its retry, the manifest debounce / manifest round / dispatch / recovery timers, and the read-out publish (`publishReadouts`: diff, one callback per changed device handed to the producer's `post`) | `Worker :60-325`, `tal_nst.hpp:94-102` |
| libnst actuation thread | runs `KnobRegistry::onRequest`: finds the knob, marks it busy, posts the producer's setter onto the producer's loop and waits up to `kApplyTimeout`; never runs the setter itself | `nst_knobs.cpp:369-510`, `nst_knobs.hpp:43-45` |

Lock order. `mutex_` (registry, counters, published state) is taken first;
`queueMutex_` (the value queue) is taken inside it (`updateRecord`
`:1273-1281`, `updateTelemetry :912-918`); `Worker::jobMutex_` is taken
inside `mutex_` too (every `worker_->post` under the lock, e.g. `:771-773`).
The knob table has its own mutex (`nst_knobs.hpp` `Table::mutex`) and is
never held together with either: `onRequest` releases it before posting
(`nst_knobs.cpp:380-412`), and the module's poster takes `mutex_` only
after (`nst_module.cpp:423-434`). `Registration::streamable` is an atomic
read without a lock on the producer path (`:1264`).

The worker publishes its flags as one `State` under `mutex_` after every
loop iteration (`publishState :1503`, loop `:253-259`), so `state()`,
`streaming()` and `statistics()` return a consistent snapshot from any
thread (`tal_nst.hpp:78-84`).

## How to review this change

### Reading order (seven layers of about 30 minutes)

| layer | files and lines | the invariant it owns |
|---|---|---|
| 1. API and contract | `lib/include/tal.hpp:120-205`, `lib/include/nst/types.hpp` (172 lines) | the producer-facing calls are static, copy their inputs, and the ones marked `noexcept` never throw (`tal_nst.hpp:338-340`, `contained :783-795`, counter `caller_exceptions`); producers never include libnst (`types.hpp:16-19`) |
| 2. Identity and detail | `lib/nst/nst_identity.{hpp,cpp}`, `lib/nst/nst_detail.{hpp,cpp}` | URN = low 62 bits of SHA-256(identity) (`nst_identity.cpp:15-31`); a second identity hashing to a taken id is refused (`DeviceIdRegistry::claim :42-50`); the fallback detail and which schemas send the serial (`nst_detail.cpp:11-40`) |
| 3. Record path and worker | `nst_module.cpp` `Worker :60-325`, `namespaceInit :348-465`, `mapTelemetryLocked :595-781`, `registerRecordLocked :1083`, `rebindLocked :1099`, `updateRecord :1160-1284`, `workerLoadCatalogue :1533-1714`, `workerRegister :1829` | first sight, rebind, held-while-loading, bounded drop-oldest queue (`kQueueCapacity`), no blocking call on the producer thread; `namespaceInit` returns before the catalog is read |
| 4. Failure and configuration | `workerDrain :2099`, `workerDispatch :2166`, `resetReadings :2215`, `armLostRetry :2282`, `registerLost :2305`, `workerRecover :2338`, `flushPending :2358`, `isNumericUdpEndpoint :2391`, `workerApplyConfig :2427-2545`, `rearm :2547`, `success :2921`, `failure :2930-2965` | one probe batch while sends fail; 10 failures suspend; 5 s doubling to 300 s; flush before disable or endpoint change; numeric UDP endpoint only |
| 5. Knobs | `nst_knobs.cpp` `registerKnob :206`, `onRequest :369-510`, `release :512`; `nst_module.cpp` `bindKnobsOnAnchorLocked :1120`, `registerKnob :2664`, `mapKnobLocked :2725`, `workerRegisterKnob :2833` | one request in flight per knob; busy until the setter's Done; generation token defeats a late or repeated Done; the setter runs on the producer's loop, never on the library thread; 10 s wait |
| 6. The only D-Bus | `lib/nst/nst_settings.{hpp,cpp}`, `workerSettingsRead :2609`, `workerSettingsReply :2630` | one asynchronous `GetAll` chain over the telemetry and actuation settings objects and one `PropertiesChanged` match per object, on the worker's own connection; nothing else: the module serves no object (test `NoDbusReadIsIssuedForAnyDevice`) |
| 7. Device read-out | `lib/include/nst/types.hpp` (`DeviceReadout`, `KnobReadout`, `DeviceReadoutChanged`), `tal.hpp` (`nstDevices`, `nstDevice`, `onNstDeviceChanged`), `nst_module.cpp` section "device read-out" (`readoutsLocked`, `publishReadouts`, `onNstDeviceChanged`) | the module reports, the producer publishes: snapshot under `mutex_`; one callback per changed device, replay on subscribe, `removed` on the last withdrawal, handed to the producer's `post` outside the lock, never run on the worker |

### Risk areas to look at

- Producer-thread lock hold time: everything in `updateRecord` runs under
  `mutex_`, including the first-sight catalog lookup and SHA-256. The
  batch histogram (`nst.batch_time.*`, `nst.batch_cpu.*`, `:929-975`)
  measures it; OpenSSL is warmed on the worker before any first sight
  (`:1607-1621`). Test `BlockedLoggingNeverHoldsTheProducerLock`.
- Identity view lifetime: the record's `identity` is a view into the
  producer's buffer, compared by content on every record (`sameIdentity
  :1047-1057`) and copied at first sight (`metaFrom :1036`). Tests
  `SameIdentityInAnotherBufferIsNotARebind`,
  `SameBufferWithChangedContentIsARebind`.
- Endpoint change against in-flight values: a known gap ("Known gaps").
- Knob Done after a timeout or after registry destruction:
  `nst_knobs.cpp:432-444` (weak reference to the table, generation
  check in `release :512-520`). Tests `TimeoutKeepsKnobBusyUntilDone`,
  `LateDoneAfterRegistryDestructionIsSafe`,
  `RepeatedDoneDoesNotFreeALaterRequest`.
- Catalog and daemon revision skew: the sidecar `.revision` is compared
  at load (`:1580-1604`) and the producer's compiled-in revision once per
  process (`checkRevisionLocked :1059-1081`); the offset/name guard
  (`:662-677`) is the hard stop. Tests `RevisionMismatchIsCountedOnce`,
  `RevisionFromTheDefinitionIsCheckedOnce`.

### Invariant to test

The four test programs hold 200 tests (`nst_knobs_test` 29,
`nst_settings_test` 22, `nst_module_test` 139, `nst_wire_schema_test`
10); `lib/test/tal_utest` adds the aggregator-level checks. The ones that pin the rules above:

| rule | test (`lib/nst/test/*_test.cpp`) |
|---|---|
| `namespaceInit` returns at once; registrations made while the catalog loads are held and mapped | `InitReturnsBeforeTheCatalogueIsReadAndMapsHeldRegistrations`, `FirstSightWhileCatalogueLoadingIsHeldWithItsValue` |
| a missing catalog leaves the module inert, not the daemon | `MissingCatalogueLeavesTheModuleInert`, `BeforeInitEverythingIsInert` |
| first record with definition and identity registers and streams its value | `FirstRecordWithDefinitionAndIdentityRegistersAndStreamsItsValue`, `NaNFirstRecordRegistersWithoutAValue` |
| empty identity dropped before any lookup; no definition means not a NST value | `RecordWithEmptyIdentityIsDroppedBeforeLookup`, `RecordWithoutDefinitionForUnknownKeyIsCountedUnregistered` |
| identity compared by content; rebind replaces the key and removes an emptied device | `SameIdentityInAnotherBufferIsNotARebind`, `SameBufferWithChangedContentIsARebind`, `IdentityChangeRebindsKeyAndRemovesTheEmptiedDevice`, `RefusedRebindLeavesTheOldRegistrationIntact` |
| one wire identity per key; the second claim is refused | `DuplicateWireIdentityIsRefusedUntilTheOwnerUnregisters`, `UnregisterThenFirstSightOfTheSameKeyKeepsOneWireIdentity`, `SameIdentityUnderAnotherSchemaIsRefusedByTheWorker` |
| a refused first sight is counted once per (key, identity) | `RefusedFirstSightIsCountedOncePerKeyAndIdentity`, `PermanentlyRefusedRegistrationIsNotRetried` |
| id layout caps (L9) refuse before the shift | `IdOffsetAboveTheLayoutCapIsRefused`, `SensorIdConversionsAreChecked` |
| queue is bounded, oldest dropped | `QueueOverflowDropsTheOldestValue` |
| a failed Dispatch resets the readings and opens one probe batch | `FirstDispatchFailureResetsReadingsAndStopsAdding`, `DispatchThrowIsAFailureToo`, `AddValueFailureResetsTheReadings`, `ValueStoredDuringAResetIsNotFlushedLater` |
| 10 consecutive failures suspend and arm recovery | `TenFailuresSuspendAndArmRecovery` |
| recovery re-arms, resets and sends the manifest; success resets the backoff | `RecoverySucceedsAndSendsManifest` |
| the manifest goes out in rounds of per-device parts, at most 128 entries a tick; the library's automatic send is off | `ARoundCoversEverySensorOfEveryDeviceOnceInChunks`, `TheLibrarysAutomaticManifestSendIsOff`, wire guard `ManifestPartEqualsTheWholeManifest` |
| a change during a round is followed by one full round; a switch-off stops the round, a switch-on starts a fresh one | `AChangeDuringARoundIsFollowedByAFullRound`, `SwitchOffDuringARoundStopsItAndSwitchOnStartsAFreshOne`, `ActivationAfterARejectedApplyStartsARound` |
| a removed device is never called again; a refused part is counted and skipped; the round repeats every 5 min without a read-out publish | `ARemovedDeviceIsNeverTouchedAfterRemoval`, `ARefusedPartIsCountedAndTheRoundGoesOn`, `ThePeriodicRoundRepeatsWithoutPublishingTheReadout` |
| after an activation (switch-on, endpoint change, library active again, recovery) the round is repeated 1 s, 3 s and 10 s later, then every 5 min; a switch-off cancels, a new activation restarts; a change or a long round in the window adds no unbounded rounds; an empty repeat is skipped | `RepeatsFollowASwitchOnAtTheStatedTimesThenThePeriodicRound`, `RepeatsFollowAnEndpointChangeAndARejectedApplyToo`, `ASwitchOffCancelsTheRepeatsAndNothingIsArmedWhileInactive`, `ASecondActivationRestartsTheRepeats`, `AChangeInTheRepeatWindowDoesNotMultiplyTheRounds`, `ARoundLongerThanTheRepeatTimesNeitherOverlapsNorPilesUp`, `ARepeatWithNothingToAnnounceIsSkipped`, `RecoveryRestartsTheManifestRepeats`, `TheFirstManifestRepeatComesByItselfAfterASecond` |
| a sensor new in the library's manifest is announced after the settle also when its reading is not handed back or the library throws; a retry that adds nothing new arms nothing | `ANewSensorIsAnnouncedAlsoWhenItsReadingIsNotAcquired` |
| recovery without success doubles the backoff; disable cancels, enable re-arms | `RecoveryWithoutSuccessDoublesTheBackoff`, `RecoveryTimerDoesNothingOnceStreamingIsDisabled`, `RecoveryWhenNotSuspendedIsANoOp` |
| a lost reading is retried without a suspension, at the doubling backoff | `LostReadingIsReacquiredWithoutASuspension`, `LostReadingRetryBacksOff`, `ReleaseFailureDuringResetLeavesTheReadingUntilRearm` |
| endpoint form: numeric host, UDP only | `EndpointFormIsNumericUdpOnly`, `InvalidEndpointIsRejectedAndCounted`, `TypedEndpointReachesTheLibraryAsAUdpUri` |
| endpoint change quiesces, re-points, re-applies transport parameters and announces again | `EndpointChangeRepointsAndAnnouncesAgain` |
| disable flushes the pending batch | `DisableFlushesThePendingBatch`, `RefusedFlushIsCountedOnceWhenABatchWasPending` |
| a transport the producer cannot use streams nothing and is counted once | `ATransportTheProducerCannotUseStreamsNothing`, `RepeatedUnusableTransportCountsOneFailure`, `NonUdpTransportAndPortZeroAreReported` |
| actuation endpoint is the actuation object's host and port over TCP, never the telemetry one in its place | `ActuationEndpointIsTheActuationObjectDestinationOverTcp`, `TwoObjectsComposeBothUrisFromTheirOwnDestinations`, `ActuationDestinationProblemsAreReported`, `ActuationNeedsTheSwitchAndItsOwnDestination`, `InterfaceDefaultsWhenPropertiesAreAbsent`, `ActuationEndpointIsAppliedAndReannounces` |
| settings: the telemetry then the actuation object, merged; either object absent is an error like any other, nothing is read in its place | `ReadChain.ReadsTheTelemetryThenTheActuationObjectAndMergesThem`, `AnAbsentTelemetryObjectIsAnErrorLikeAnyOther`, `AnErrorOfEitherStepEndsTheChain`, `ObjectAbsentError.NamesTheFourErrorsOfAMissingObjectOrInterface`, `MergeActuation.PrefixesEveryActuationPropertyAndKeepsTelemetry` |
| settings: the Transport value carries the per-interface prefix; any other prefix is not a transport the producer can use | `TransportName.AcceptsThePerInterfacePrefixesOnly`, `EndpointsFrom.OnlyThePerInterfacePrefixStreams` |
| settings: read once the library is up, re-read on change, error keeps the configuration and retries | `AreReadOnceTheLibraryIsUpAndApplied`, `ChangeNotificationTriggersANewRead`, `ANewReadReplacesOneInFlight`, `ErrorReplyCountsAndKeepsTheConfiguration`, `ReadFailureCountsAsASettingsFailure`, `MissingOrMistypedPropertiesFallBackToDefaults` |
| settings bus unavailable: the module runs without settings | `UnavailableBusLeavesTheModuleWithoutSettings` |
| knob: a request goes through the producer's setter on the producer's loop | `RequestGoesThroughTheProducerSetterAndIsCounted`, `RequestPostsToTheLoopAndNeverAppliesOnTheCaller` |
| knob: one request in flight, second refused, busy until Done even after timeout | `SecondRequestWhileInFlightIsRefusedNotQueued`, `TimeoutKeepsKnobBusyUntilDone`, `NoDoneWithinTimeoutIsFailedAndLateDoneIgnored`, `RegisterWhileInFlightIsRefused` |
| knob: a repeated or late Done cannot free a later request; safe after registry destruction | `RepeatedDoneDoesNotFreeALaterRequest`, `LateDoneAfterRegistryDestructionIsSafe` |
| knob: post failure or throwing setter fails the request and frees the knob | `PostFailureIsFailedAndFreesTheKnob`, `PostFailureFailsTheRequestAndFreesTheKnob`, `ApplyThrowingIsFailed` |
| held knob binds on the first record of its anchor; one with an identity binds at once | `HeldKnobBindsOnFirstRecordOfItsAnchor`, `HeldKnobOnAnotherPathBindsThroughAnchorPath`, `HeldKnobNeverAnchoredIsCountedNotAnnounced`, `KnobWithIdentityBindsAtOnce` |
| knob re-registered under another identity un-announces the old device; unannounced catalog knob is not offered | `ReRegisterUnderAnotherIdentityUnannouncesTheOldDevice`, `UnannouncedCatalogueKnobIsRegisteredButNotOffered` |
| every knob registration refusal is counted and logged by its one reason | knob core: `RegisterWithoutApplyIsRefusedAsNoApply`, `RegisterWithAnIdentityThatYieldsNoLocatorIsInvalidIdentity`, `RegisterOfALocatorBehindAnotherKeyIsLocatorTaken`, `RegisterWhileInFlightIsRefused`, `EveryReasonHasAName`; module: `RefusalNoApplyIsCountedAndLoggedByReason`, `RefusalNoPostIsCountedAndLoggedByReason`, `RefusalNoDefinitionIsCountedAndLoggedByReason`, `NoCatalogueIsCountedAndLoggedByReason`, `RefusalSchemaUnknownIsCountedAndLoggedByReason`, `RefusalLocatorTakenIsCountedAndLoggedByReason`, `RefusalBusyIsCountedAndLoggedByReason`; `identity_collision` has no test (two identities with one 62-bit digest cannot be constructed), its name is pinned by `StatisticsSnapshotNamesEveryCounter` |
| locator from the identity: UUID text as bytes, other text digested | `DeviceUuidTextOrder`, `DeviceUuidRejectsBadText`, `OtherTiersDigestTheValue`, `MakeLocatorCarriesIndex` |
| describe before the bind makes the first manifest final; after, one re-add and one manifest; empty fields keep | `DescribeBeforeFirstBindMakesTheFirstManifestCarryTheDetail`, `DescribeAfterBindReAddsTheSensorsOnceAndSendsOneManifest`, `DescribeWithEmptyFieldsKeepsTheCurrentValues`, `DescribeBeforeInitIsKeptForTheFirstBind` |
| per-schema serial rule; detail survives a rebuild | `GpuSerialHandedOverIsNotSent`, `CpuDescribedByTheProducerCarriesIdSerialAndModel`, `UndescribedDevicesKeepTheFallbackDetail`, `CpuDetailSurvivesTheDeviceAcrossARebuild` |
| no D-Bus read for any device; the producer is never blocked or thrown at | `NoDbusReadIsIssuedForAnyDevice`, `ProducerIsNeverBlockedOrThrownAtByALibraryThatMisbehaves`, `BlockedLoggingNeverHoldsTheProducerLock`, `WorkerJobThatThrowsIsLoggedNotFatal` |
| read-out: snapshot from the registry; replay on subscribe; one callback per device change with complete lists; removal callback; handed to `post` on the worker and run on the producer's loop, never under the lock; one subscriber per process; a throwing `post` is counted and retried | `ReadoutSnapshotListsTheDeviceWithItsSensorsKnobsAndDetail`, `SubscribeReplaysEveryCurrentDevice`, `DeviceAppearingYieldsOneCallbackWithCompleteLists`, `DetailChangeYieldsOneCallbackWithTheNewDeviceId`, `LastRegistrationWithdrawnYieldsARemovedCallback`, `CallbackIsHandedToPostOnTheWorkerAndRunsOnTheProducerLoop`, `SecondSubscriberReplacesTheFirstAndIsLoggedOnce`, `EmptyCallbackClearsTheSubscription`, `PostThatThrowsIsCountedAndTheDeviceIsReportedAgain`; `lib/test/tal_utest.cpp`: `NstReadoutBeforeInitIsEmptyAndSubscribeIsDropped`, `NstReadoutIsReachableAndEmptyWithoutRegistrations` |
| every counter has a stable name | `StatisticsSnapshotNamesEveryCounter`, `StatisticsFollowTheCounters`, `SnapshotsAreConsistentWhileTheWorkerChangesThem` |
| generated rows match the loaded database | `GeneratedRowUnitsMatchTheLoadedDatabase`, `IntegerSensorTypesSaturateAtTheirLimits`, `ConversionsCoverEveryPrecision` |
| every row of the participant table below (state, reason, connected) | `NstParticipant.ReadoutBeforeInitIsStoppedLibraryNotReady`, `NstParticipantRows.MissingCatalogueIsStoppedLibraryNotReady`, `LibraryCreateFailureIsFailedLibraryLost`, `WithSettings.LibraryReleasedAtTeardownIsDeliveredAsLibraryLost`, `SettingsNotReadIsStoppedWhileTheReplyIsOutstanding`, `SettingsReadErrorIsStoppedSettingsNotReadAndRetried`, `DisabledIsStoppedWithTheReason`, `EnabledWithoutADestinationIsFailedInvalidConfiguration`, `LibraryRejectingTheConfigurationIsFailedUntilItTakes`, `ParticipantIsFailedOnAnUnusableTransportUntilTheSettingsChange`, `ParticipantIsFailedWithInvalidConfigurationOnPortZero`, `ParticipantIsRunningWhenStreamingAndStoppedWhenDisabled`, `SendFailure.RunningConnectedWhileSendsSucceed`, `SendFailingIsRunningNotConnected`, `SuspendedIsRunningNotConnected`, `SuspendedIsStillRunningButNotConnected` |
| one callback per change of state, reason or connected and none on an unchanged recomputation; the subscription replays the current read-out once; one subscriber per process; the callback runs through the producer's `post` on its loop, never on the worker, with no module lock held while posting | `WithSettings.EachVisibleChangeIsDeliveredOnceAndNothingElse`, `SubscriptionReplaysTheCurrentReadoutOnce`, `ASecondSubscriberReplacesTheFirst`, `CallbackRunsOnTheLoopThreadNeverOnTheWorker`, `ParticipantChangesReachTheSubscriberThroughThePost` |

### How to run the tests

```
meson setup build -Dnst=enabled -Dtests=enabled
meson test -C build nst_knobs_test nst_settings_test nst_module_test
```

Needs: libnst found by pkg-config (`meson.build:21`), `flatc`
(`lib/gen/nst/meson.build`, compiles the catalog to
`nvidia-5703.schemadb.bin`), python3 (the catalog tools), OpenSSL,
sdbusplus and sdeventplus (the settings read and the worker loop); not
phosphor-dbus-interfaces (the module serves no object). The
tests load the schema database this build generated: `test/meson.build`
sets `NST_CATALOGUE` to its path (`test/meson.build:49-52`); the module
tests fall back to `nvidia-5703.schemadb.bin` in the working directory
(`nst_module_test.cpp:41-45`). No D-Bus connection, device or socket is
needed (`test/meson.build:1-4`).

### Out of scope of this change

The NST gateway on the BMC (`nst-gateway-openbmc`), the Redfish NST
resource in bmcweb that writes the settings object, the producer-side
changes in nsmd and pldmd (setting the two record fields, `describeDevice`,
`registerKnob`, publishing the read-out objects from `onNstDeviceChanged`:
dgx/bmc/nsmd!4317, dgx/bmc/pldm!3279; dgx/bmc/bmcweb!12048 reads them by
interface), the D-Bus interface definitions in phosphor-dbus-interfaces
(dgx/bmc/phosphor-dbus-interfaces!1923 drops
`Producer`), and knob persistence (a knob is a one-shot write;
the mode is part of the catalog name, `types.hpp:86-98`).

## Lifecycle states

### Catalog (`CatalogueState`, `tal_nst.hpp:326-336`)

| state | entered by | what a registration does |
|---|---|---|
| `Unloaded` | construction; a worker that could not start (`:456-460`) | refused, counted `unmapped` (`:582-585`, `:1221-1227`); knobs `knobs_refused.no_catalogue`, log `knob ... refused: no_catalogue` written by the caller after the lock (no worker yet) (`registerKnob`) |
| `Loading` | `namespaceInit` (`:352-354`), before the worker thread starts | held in `pendingTelemetry_` / `pendingKnobs_` with its value, counted `accepted_before_catalogue` (`:564-581`, `:1196-1220`, `:2710-2719`) |
| `Loaded` | `workerLoadCatalogue` read the file (`:1533`) | mapped at once (`mapTelemetryLocked :595`); the held ones are mapped first, in order (`:1622-1696`) |
| `Missing` | `workerLoadCatalogue` could not read the file | as `Unloaded`; the library is never created (`:387-391`), log `schema database ... not loaded ...; module inactive` (`:1709`) |

### Streaming (`State`, `tal_nst.hpp:254-262`; `streaming()` `:417-418`)

| state | flags | entered by |
|---|---|---|
| inactive | `libraryReady`, `enabled` false or `active` false | library created (`:392-445`, log `libnst <ver> ready for <proc>, inactive`); `Enabled` false; or no usable endpoint |
| enabled, no endpoint | `enabled` true, `active` false | `Enabled` true with an empty, rejected or unusable endpoint (`:2474-2482`) |
| active | `enabled && active && !suspended` | `workerApplyConfig` sets libnst `ACTIVE` true (`:2478-2482`); a manifest round starts at once when the endpoint changed, streaming was just enabled or the library became active again (end of `workerApplyConfig`) |
| suspended | `suspended` true | the 10th consecutive add/dispatch failure (`failure :2940-2954`); recovery timer armed |
| back to active | `suspended` false | `workerRecover` → `rearm` (`:2338-2356`, `:2547-2561`); or a configuration change while enabled (`:2531-2534`); disable cancels the timer (`:2527-2530`) |

`sendFailing` is a sub-state of active: after one failed Dispatch, only one
probe batch is open at a time until a Dispatch succeeds (`workerDrain
:2118-2121`, `workerDispatch :2201-2205`, `success :2921`).

### Knob (`nst_module.cpp`, `nst_knobs.cpp`)

| state | meaning | entered by |
|---|---|---|
| held | declared with an empty identity; keyed by anchor path | `registerKnob :2686-2706` (`knobs_held`) |
| bound, announced | in the knob table and in the device's manifest | first record of the anchor with an identity (`bindKnobsOnAnchorLocked :1120`) or a declaration with an identity (`mapKnobLocked :2725`), then `workerRegisterKnob :2833` (log `knob announced ...`) |
| bound, not announced | known to the catalog, absent from the read-out, never on the wire; its setter never runs | catalog `announce == false` (`:2840-2848`, log `registered, not announced`) |
| busy | one request in flight | `onRequest :397-412`; a second request is refused with `Failed` and logged (`nst_knobs.cpp:401-407`) |
| free again | | the setter's `done()` with the matching generation (`release :512-520`); a timeout does not free it (`:479-482`) |
| rebound | identity of the anchor changed | `bindKnobsOnAnchorLocked :1134-1149`: the old identity is un-announced first (`mapKnobLocked :2731-2746`) |

## Errors and recovery

| event | what happens | numbers | code |
|---|---|---|---|
| `AddValue` throws, `Dispatch` returns false or throws | counted `failures`; the readings are released and re-acquired so the library holds at most one batch (`values_dropped`); only one probe batch is open until a success | | `failure :2930`, `resetReadings :2215`, `workerDispatch :2187-2205` |
| 10 consecutive such failures | streaming suspended, recovery timer armed, log `<n> consecutive failures, streaming suspended, recovery in <s> s` | `kMaxConsecutiveFailures` 10 (`tal_nst.hpp:286`) | `:2940-2954` |
| recovery timer fires while suspended | re-arm, reset readings, manifest sent again, `recoveries` + 1; the delay for the next cycle doubles | `kRecoveryInitial` 5 s, doubling to `kRecoveryMax` 300 s (`tal_nst.hpp:287-288`) | `workerRecover :2338-2356`, `rearm :2547` |
| a Dispatch succeeds | consecutive count, `sendFailing` and the backoff reset | backoff back to 5 s | `success :2921-2928` |
| `Enabled` set false | recovery timer canceled; the pending batch is flushed first | | `:2527-2530`, `flushPending :2358` |
| `Enabled` set true again, or any configuration change while enabled | `rearm` (fresh start), manifest at once when active | | `:2531-2538` |
| a reading the library does not hand back at a reset | left null, counted (`library_registered` decremented); retried by the recovery timer without a suspension | at the current backoff, doubling | `resetReadings :2270-2280`, `armLostRetry :2282`, `registerLost :2305` |
| the library refuses a registration for good (device bound to another schema, `AddDevice` refused or threw, `AddSensor` threw) | counted once, never retried; a rebind makes a new registration | | `markRefused :2295`, counter `registrations_refused_permanent` |
| telemetry endpoint not of the form `udp://<digits and dots>:<1..65535>` | rejected, counted `Config`, no endpoint, log `endpoint '...' rejected: only numeric udp://host:port` | | `isNumericUdpEndpoint :2391-2425`, `:2435-2440` |
| settings `Transport` not UDP, or `Port` 0, with an `Address` set | no telemetry endpoint composed; the problem is counted once until it changes | | `endpointsFrom`, `nst_settings.cpp:264-290`, `workerSettingsReply :2648-2656` |
| actuation object `Transport` not TCP, or `Port` 0, with its `Address` set | no actuation endpoint composed; counted like a telemetry problem (a telemetry problem is reported first) | | `nst_settings.cpp:291-328` |
| telemetry or actuation object absent, or any other `GetAll` error | counted `Settings`, the current configuration is kept, retry armed; nothing is read in the object's place, the module reports `SettingsNotRead` until the objects are there | | `readChain`, `isObjectAbsentError` |
| actuation endpoint without the `tcp://` prefix | rejected, counted `Config`, actuation off | | `:2486-2493` |
| actuation endpoint refused by the library | counted; the previous value is kept so the next read retries | | `:2494-2500` |
| settings bus unavailable at attach | log `settings bus unavailable`; the module runs without settings; `applyConfig` is the only configuration path | | `:240-250`, test `UnavailableBusLeavesTheModuleWithoutSettings` |
| settings read cannot be sent, or the reply is an error | counted `Settings`, the current configuration is kept, retry armed | `kSettingsRetry` 5 s (`tal_nst.hpp:291`) | `:2609-2641` |
| knob registration refused | counted `knobs_refused` and one `knobs_refused.<reason>`; one warning line per refusal, `knob <path> <interface> <property> refused: <reason>`, written on the worker thread (a producer-thread refusal posts the composed line to it; before `namespaceInit`, with no worker, the caller writes it after the lock); a knob-core refusal also counts `failures` (`Registration`) | reasons `no_apply`, `no_post`, `no_definition`, `no_catalogue`, `schema_unknown`, `identity_collision` (module, producer thread), `invalid_identity`, `locator_taken`, `busy` (knob core `KnobRegistration`, worker) | `registerKnob`, `mapKnobLocked`, `workerLoadCatalogue`, `workerRegisterKnob`, `logKnobRefusalLocked`; `nst_knobs.cpp` `registerKnob` |
| knob request while a request is in flight | refused with wire status `FAILED`, counted `knobs.refused_busy`, one warning line per refusal | | `nst_knobs.cpp:397-407` |
| the setter does not call `done()` in time | the controller gets `FAILED` (Timeout maps to FAILED, `toActuationStatus :143`), counted `knobs.timeouts`; the knob stays busy until the real `done()` | `kApplyTimeout` 10 s (`tal_nst.hpp:799`) | `nst_knobs.cpp:470-482`, test `TimeoutKeepsKnobBusyUntilDone` |
| the setter throws, or the post to the producer's loop throws | the request fails and the knob is freed | | `nst_knobs.cpp:446-468` |
| a manifest part fails (the library throws) | counted `Manifest`, never a suspension; the round goes on with the next part and is not counted in `nst.manifests`; the next round (a change, or the periodic one) sends everything again | | `workerManifestStep` |
| the read-out subscriber's `post` throws | counted `readout_post_failed`, one warning line per publish; the device is reported again at the next change; streaming unaffected | | `publishReadouts` |
| catalog file missing | module inactive, every registration `unmapped`, daemon unaffected | | `:387-391`, `:1709` |
| worker thread cannot be created | `namespaceInit` returns false, state back to `Unloaded`, log `worker not started` | | `:454-462` |
| anything thrown inside a producer-thread call | caught, counted `caller_exceptions`, the call returns normally | | `contained :783-795` |

Every failure kind logs at most once per `kLogRateLimit` 60 s
(`tal_nst.hpp:290`, `shouldLog :2967`); the suspension line is not
rate-limited.

## Build and enable

| item | value |
|---|---|
| meson option | `nst` (feature, default `auto`: the module is built when libnst and flatc are found; `enabled` makes their absence a configure error; `disabled` never) (`meson_options.txt:40-45`, `meson.build:19-34`) |
| compile definition | `ENABLE_NST` is defined for the whole library when the module is in; producers use their own guard |
| dependencies | libnst (`nst_api.h`, transport, schema database loader), OpenSSL (SHA-256 of the identity), flatc (compiles the catalog to the schema database), sdbusplus and sdeventplus (the settings read on the worker's own connection, the worker loop); no phosphor-dbus-interfaces: the settings interfaces are addressed by name (`nst_settings.hpp:40-53`) and the module serves no object |
| public NST types | `lib/include/nst/types.hpp`, namespace `tal::nst`, installed as `<nst/types.hpp>`: the types the generated header is written in (Definition, SchemaInfo, DefinitionRow, KnobType, KnobDefinition) the parameter types of the NST calls (DeviceInfo, KnobMeta, KnobApply, KnobDone, KnobStatus, LoopPost) and the read-out types (DeviceReadout, KnobReadout, DeviceReadoutChanged, ParticipantReadout, ParticipantState, ParticipantReason, ParticipantChanged); tal.hpp defines no NST type, only the calls |
| generated at build | `lib/gen/nst/definitions.hpp` (the constants a producer includes as `<nst/definitions.hpp>`, installed to `/usr/include/nst`), `nvidia-5703.schemadb.bin` and its `.revision` sidecar, `sensor-manifest.static.json` (`lib/gen/nst/meson.build`) |
| schema database path | `-Dnst-catalogue=<path>`, default `/usr/share/nst/schemas/nvidia-5703.schemadb.bin` (`meson_options.txt:46-51`, `NST_CATALOGUE_PATH :66-68`). The worker reads it after `namespaceInit` has returned (`:380-381`, `workerLoadCatalogue :1533`); records and registrations arriving meanwhile are held and mapped once it is in (`:1196-1220`); without it the module is inactive and logs `schema database ... not loaded` (`:1709`) |
| producer build | the producer compiles with `<nst/definitions.hpp>` from a nvidia-tal built with NST; its own meson gates the NST code on that header |

Without NST the two record fields and the `Definition` type still exist
(they are in the common headers, `common/utills.hpp:49,65`), the module is
not compiled and every NST call is a no-op.

## Runtime configuration

The module reads the NST settings objects of the settings service
`xyz.openbmc_project.Settings` and nothing else (`nst_settings.hpp`):

| object | interface | properties the module reads |
|---|---|---|
| `/xyz/openbmc_project/telemetry/nst/telemetry` | `com.nvidia.Telemetry.Nst.Telemetry` | `Enabled`, `Address`, `Port`, `Transport`, `AllowedTransports` |
| `/xyz/openbmc_project/telemetry/nst/actuation` | `com.nvidia.Telemetry.Nst.Actuation` | `Enabled`, `Address`, `Port`, `Transport`, `AllowedTransports` |

The single object of images built before the split
(`/xyz/openbmc_project/telemetry/nst`, `com.nvidia.Telemetry.Nst`) is gone
from phosphor-dbus-interfaces and is not read.

One read is a chain of asynchronous `Properties.GetAll` calls
(`readChain`, `nst_settings.cpp:191-232`): the telemetry object, then the
actuation object, merged into one property map in which the actuation
object's properties carry the `Actuation` prefix (`ActuationEnabled`,
`ActuationAddress`, `ActuationPort`, `ActuationTransport`;
`mergeActuation`). An error of either step, the object absent
(`UnknownObject`, `UnknownInterface`, `UnknownMethod`, `UnknownProperty`;
`isObjectAbsentError`) as much as the settings service not up, is a
settings failure: nothing is read in the object's place, the current
configuration is kept, the module reports `SettingsNotRead` until a read
succeeds, and the read retries after 5 s (`kSettingsRetry`,
`:2609-2641`). One `PropertiesChanged` match per object re-reads the
chain (`nst_settings.cpp:38-58`). The first read happens once the library
is up; if the bus cannot be attached the module runs without settings
(`:240-250`).

| property | default | effect |
|---|---|---|
| telemetry `Enabled` | false | master switch; off means registered but not streaming |
| telemetry `Address`, `Port`, `Transport` | none, 9091, UDP | the telemetry endpoint `udp://Address:Port` (`nst_settings.cpp:264-290`). `Address` must be a numeric IPv4 host: `isNumericUdpEndpoint` (`:2391-2425`) accepts digits and dots only, so a host name is rejected and counted. A `Transport` other than UDP, or `Port` 0, composes no endpoint. The value carries the per-interface prefix (`com.nvidia.Telemetry.Nst.Telemetry.Transport.UDP`; `transportName`); a value with another prefix is not a transport the producer can use |
| telemetry `AllowedTransports` | | read (the parser knows the `as` type) and not applied: the UDP-only rule above is the producer's |
| actuation `Enabled` (`ActuationEnabled`) | false | opens the actuation channel |
| actuation `Address`, `Port`, `Transport` | none, 9091, TCP | the actuation endpoint `tcp://Address:Port` (`nst_settings.cpp:291-328`); a `Transport` other than TCP, or `Port` 0, composes none; no `Address` means nothing to dial (the telemetry destination is never taken in its place). On the HMC both objects name the gateway's ingress, so the two destinations are equal by construction, not by code. The module accepts only the `tcp://` prefix (`:2486-2493`) |

A property that is absent or of another type takes the default
(`nst_settings.cpp:248-262`). Changes apply live; the last applied
configuration is logged as `NST: config applied: enabled ..., active ...,
endpoint ..., actuation ..., suspended ...`. On the HMC the objects are
written by the Redfish NST resource under the Manager (bmcweb), on the
BMC by the gateway setup; both are outside this change.

## Device identity

Every value a producer feeds names the device it belongs to by an
**identity**: an opaque, stable, per-device text the producer owns. The
module never parses it. It hashes it into the DeviceURN `device_id`
(SHA-256, low 62 bits; `nst_identity::deviceIdFromUuid`
`nst_identity.cpp:15-31`), compares it by content to detect a device swap
behind a key (rebind, `sameIdentity :1047-1057`), and keys
`describeDevice` and `registerKnob` on it. The URN therefore never changes
as long as the identity text does not.

Requirements on the identity text:

- unique per physical device within the producer;
- unchanged across an HMC flash, a BMC flash, a device firmware update and
  a power cycle (the URN is the listener's long-term handle);
- agreed per device type, so two producers never name one device two ways.

On the VR platform the identity is the device position text from the
platform configuration (`GPU_0`, `CPU_1`), for NSM and PLDM devices
alike, so the URN of a device is the same on every tray. Another producer (dbus-sensors, for example) or
another platform picks its identity from the tiers in
`lib/nst/nst_identity.hpp:43-57` (`Tier`: device UUID, FRU serial,
composed, synthetic) and repeats the identity evaluation (Redfish match
and persistence across flash, update, power cycle and swap; the evaluation
record is kept with the NST program documents) before its first delivery.

What the identity becomes on the wire, per device type on VR
(`urnUuidString :3250`, schema ids from `catalogue/README.md`):

| schema | producer | identity text fed on records | on the wire |
|---|---|---|---|
| `gpu` | nsmd | the GPU's position text (`GPU_<n>`) | DeviceURN `47160000-0100-8000-<hash>`: the 16 wire bytes as UUID text (IANA 5703 little-endian, schema 1, the version nibble in byte 6, the 62-bit SHA-256 of the identity around the variant bits in byte 8). Knob `DeviceLocator.uuid`: the identity itself as 16 UUID bytes |
| `gpu_sma` | nsmd | the SMA's position text | DeviceURN `47160000-0400-8000-<hash>` |
| `processor_module` | nsmd | the module's position text | DeviceURN `47160000-0300-8000-<hash>` |
| `cpu` | pldmd | the CPU's position text (`CPU_<n>`) | DeviceURN `47160000-0200-8000-<hash>`. Knob `DeviceLocator.uuid`: the identity itself as 16 UUID bytes |

The two channels encode the same identity differently. Telemetry carries its
hash inside the DeviceURN (sensor rows of the manifest, every telemetry
packet); the identity text itself never travels there. Actuation carries the
identity as the knob `DeviceLocator.uuid` (knob manifest, actuation
requests): the 16 bytes of the UUID when the identity is UUID text, else the
first 16 bytes of its SHA-256 (`locatorUuid` `nst_knobs.cpp:125`,
`knobTierFor :2642-2662`); the locator index is omitted because every device
has its own locator (`:2860-2862`). A listener therefore joins the two
channels through the device, not by comparing the two UUIDs. Two schemas
would give one identity two URNs (the schema id is part of the UUID); the
module nevertheless binds one identity to one schema per process and
refuses a second schema for the same identity (one device, one device type;
test `SameIdentityUnderAnotherSchemaIsRefusedByTheWorker`). Two devices
with equal hashes would collide, so the second claim is refused
(`DeviceIdRegistry::claim` `nst_identity.cpp:42-50`, counter
`identity_refused`, log `device identity collides with another device`
`:686-690`). The read-out (below) carries both: the URN as
`deviceUuidv8` and the identity text as `identity`, the producer's own
key for the device.

Consequence: until a producer describes the device, the module sends the
identity text as `DeviceDetail.id` (`initialDetail` `nst_detail.cpp:21-40`).
That text is not a Redfish property, so a producer whose identity is not
the device's Redfish identifier must call `describeDevice` ("Device detail"
below) for the listener to match the device.

## Sensor and knob identity: the generated header

The device is one of three things a producer names; the other two come
from the catalog, compiled into `<nst/definitions.hpp>` at build time
(`../../catalogue/README.md`). A producer never writes a number: it names a
constant, and a name the catalog does not define does not compile.

| identity | the constant | what it carries | what it becomes on the wire |
|---|---|---|---|
| sensor | `tal::nst::<schema>::<sensor>` (a `const tal::nst::Definition*`, e.g. `tal::nst::gpu::die_temperature`) | `schemaId` (the device type), `idOffset` (the row's fixed offset in that schema), `name`, `revision` (the catalog revision this header was generated from) (`types.hpp:27-57`) | `Namespace.schema_id` = `schemaId`; `Reading.sensor_id` = `(slot << 8) + idOffset` (`sensorIdFor :469`, `kSlotShift` `tal_nst.hpp:303`), where `slot` is 0 for the device's own values (a record always registers slot 0, `metaFrom :1036`) and an instance number for repeated sub-parts; the triple (schema, device id, sensor id) is the wire key the module keeps unique (`wireOwners_`, refused as `duplicate_identity` when two keys claim one, `:728-745`) |
| knob | `tal::nst::<schema>::knobs::<name>` (a `const tal::nst::KnobDefinition*`) | `schemaId`, `name`, `type` (the wire `KnobType`, mode included: one-shot vs persistent is part of the name), `announce` (whether it appears in the knob manifest) (`types.hpp:86-98`) | a knob manifest entry of that type for the device; the locator the collector sends back is `DeviceLocator.uuid` = the device identity as UUID bytes, index omitted ("Device identity") |

Together with the device identity this gives one address per value on the
wire, (schema id, device id, sensor id), and one per knob, (locator uuid,
knob type). Schema ids and offsets are append-only in the catalog (the
ledger in `src/allocations.json`), so an address never changes meaning
across catalog revisions; a daemon and a schema database from different
revisions are detected at the first value (`revision_mismatch`,
`checkRevisionLocked :1059-1081`) and the offset/name guard refuses a row
that moved (`:662-677`).

## Device detail

**Streaming needs only the identity; the detail may come later.** The
first value that carries a definition and an identity registers the
device (its URN is the hash of the identity) and starts the stream; the
module does not wait for any detail. The detail is a separate input,
handed over through `describeDevice` whenever the producer holds it,
before or after that first value: before, the first manifest is already
final (`deviceFor :1766-1790` lays the cached detail over the initial
one); after, the stream continues unchanged and one corrected manifest
goes out (`workerDescribeDevice :2009`, `workerApplyDetail :2057`). Nothing
a producer learns later ever changes the URN.

The wire manifest carries a `DeviceDetail` per sensor: `type`, `id`,
`model_name`, `serial_number` (`manufacturer`, `model_version` and
`hw_revision` are not sent; `initialDetail` `nst_detail.cpp:21-40`,
`overlayDetail :1747`).

**What `id` is.** `id` is the value a NST listener uses to find this
device's Redfish resource. It goes on the wire as `DeviceDetail.id` and the
listener matches it against the resource's identifying property. On VR:
GPU, the Chassis `UUID` (the GUID the device reports); CPU, the
Processor `SerialNumber` (the CPU has no Redfish UUID)
(`types.hpp:158-162`). Until the producer supplies it, the module sends the
identity text as fallback, which matches no Redfish property.

What each field must be, per schema, on VR. The `id` and `model_name`
values are the producer's: the module copies what it is given
(`types.hpp:152-154`) and only enforces the serial rule
(`sendsSerial` `nst_detail.cpp:11-18`, applied at `:2028-2033`):

| schema | `id` (the Redfish match value) | `model_name` | `serial_number` sent |
|---|---|---|---|
| `gpu` | the GPU's Redfish Chassis `UUID` (the GUID the device reports) | the product name the device reports, else `gpu` | no: the serial is the module's and is shared by two GPUs (test `GpuSerialHandedOverIsNotSent`) |
| `gpu_sma` | the identity text (no Redfish identifier agreed yet) | the device Model when it reports one, else `gpu_sma` | no |
| `processor_module` | the identity text (no Redfish identifier agreed yet) | the module Model, else `processor_module` | yes, when the producer holds it |
| `cpu` | the Processor's Redfish `SerialNumber`, in the exact form Redfish serves it | the CPU Model, else `cpu` | yes: the same serial (test `CpuDescribedByTheProducerCarriesIdSerialAndModel`) |

The per-schema rules (the fallback detail and which schemas send the
serial) are `lib/nst/nst_detail.{hpp,cpp}`. The URN never changes: it is
hashed from the identity, not from the detail.

**`describeDevice` is an overlay, not a replace.** Empty fields keep the
current value (`overlayDetail :1747`), so facts may be handed over one at a
time as they become known. Calls made before the device's first value
accumulate in the detail cache (`detailCache_`, `:2017-2024`) and are
applied at the first bind; calls made before `namespaceInit` are queued and
posted right after the worker starts (`:842-871`, `:359-375`). After the
bind, each real change re-adds every bound sensor of the device (libnst
has no per-device setter; the manifest entry is replaced, `:2057-2096`) and
sends one manifest, debounced 1 s (`detail_updates`). An unchanged repeat
is a no-op (`sameDetail :1737`, `:2034-2037`). A field cannot be cleared
back to empty. The detail survives a device rebuild (a device removed and
added again announces its full detail at once; `detailCache_` is kept at
removal `:2000-2003`).

**Manifest timing.** The module sends the manifest itself, in rounds;
libnst's own periodic send is off (`MANIFEST_AUTO_SEND` false, set at each
endpoint change in `workerApplyConfig`). The library's whole-manifest send
(`Nst::DispatchManifest`, also what its timer calls) builds and sends every
entry in one call under the library's state lock, and no value can be added
or dispatched meanwhile: about 4 s at about 3000 sensors. The module never
calls it.

A round announces every sensor of every device once
(`startManifestRound`, `workerManifestStep`):

- a part is one `Device::DispatchSensorManifest` call: at most
  `kManifestChunkSensors` (128) entries of one device, in ascending sensor
  id; the library splits it into packets of `kPacketSize`;
- one timer tick sends at most 128 entries in all (the rest of one device
  and the start of the next may share a tick), and ticks are `kManifestGap`
  (20 ms) apart, so values go out between the parts. A round of 3000
  sensors takes about half a second;
- the round keeps no device handle and no sensor id between ticks: each
  tick looks the device up by identity and reads its sensor ids as they
  are then (`DeviceEntry::manifestSensors`, kept in step with `AddSensor`
  and `RemoveSensor`). A device removed during the round is passed over,
  a sensor removed is not named.

A round starts:

- at once, from the first device, when the endpoint changed, streaming was
  just enabled or the library became active again, and at the end of a
  recovery (`workerManifestNow`); a round in progress is replaced;
- on a change, after a 1 s settle (`kManifestDebounce`): a sensor
  registered (armed as soon as `AddSensor` took it, so also when the
  reading is not handed back), a sensor removed, a device removed, a
  detail change. The
  debounce timer is one-shot and is not re-armed while pending, so a burst
  of changes gives one round (`Worker::armManifest`,
  `workerManifestChanged`). When the debounce ends while a round is in
  progress, that round is not restarted (a steady flow of changes would
  keep it from ever completing); it runs to its end and one full round
  follows it one tick later;
- after each such activation, again 1 s, 3 s and 10 s after it
  (`kManifestActivationRepeats`, `armNextManifestRound`). The manifest
  travels over UDP, and a listener whose port is not open yet refuses the
  datagram without the module noticing. The listener is switched on by the
  same setting as the producers and opens its port a few hundred
  milliseconds after them on its own controller, and within about a second
  seen from another controller, so the manifest sent at the activation can
  be lost; without the repeats nothing would send it again for 5 minutes.
  The module does not look at the listener's state: the repeats are the
  same on every controller. Rules:
  - the times count from the activation, not from the end of the previous
    round;
  - a repeat never overlaps a round. One that falls due while a round is
    running starts one tick after it, and a round that started at or after
    a repeat's time (the round of a change, or a late repeat) stands in
    for that repeat. One activation therefore gives at most four rounds of
    its own, however long a round takes;
  - a repeat with no sensor to announce is skipped (not counted), its time
    is kept;
  - a switch-off drops the pending repeats, a new activation starts the
    three again;
  - a listener that restarts while streaming stays on is NOT covered: it
    gets the manifest at the next change or periodic round;
- `kManifestInterval` (300 s) after the last round ended, once the repeats
  of the last activation are done: the periodic repeat. Neither it nor the
  repeats after an activation publish a read-out (nothing changed).

A switch-off or an endpoint cleared stops the round and disarms its timer;
nothing is armed while the library is inactive. A part the library refuses
is counted (`Manifest`) and skipped, the rest of the round still goes out.
`nst.manifests` counts completed rounds.

The manifest goes out with whatever detail is known then: URN, type, `id`
(the described value, else the identity text), `model_name` (the described
Model, else the schema name), plus any other described fact. A producer
that describes the device before its first value gets a final first
manifest (on VR: the GPUs); one whose facts arrive later gets one
corrected manifest when they do (on VR: the CPU, whose Model and serial the
device reports some seconds after the producer starts). Holding the
announcement until the device is described is not implemented and not
needed for VR. While the library is inactive a manifest is not sent
(`startManifestRound`); the read-out is published regardless
(`workerManifestNow`, `workerManifestChanged`).

### The module's own D-Bus activity

Exactly one thing: the settings read (`lib/nst/nst_settings.cpp:33-132`),
one chain of asynchronous `Properties.GetAll` calls over the NST settings
objects (telemetry, actuation) and one `PropertiesChanged` match per
object that re-triggers the read, on the worker's own connection.

Nothing else: no D-Bus read for any device, no method call to any other
service, no other match, no object served (the producer publishes the
read-out it is handed, "Device read-out" below) (test
`NoDbusReadIsIssuedForAnyDevice`). A record's
`associatedEntityPath` is not used for the detail (`updateTelemetry
:873-878` ignores it).

### How the producer hands the detail over

Through `describeDevice(identity, DeviceInfo{id, modelName, serialNumber})`
(see "API"). When a producer calls it is the producer's business: as soon
as it holds a fact, ideally before the device's first value (the first
manifest is then final), otherwise whenever the fact arrives (one manifest
re-send). How each producer obtains the facts is documented in that
producer, not here.

## API

The producer-facing calls, all static on `tal::TelemetryAggregator`
(`lib/include/tal.hpp:120-205`, where each carries its full comment); their
parameter types are in `<nst/types.hpp>`, namespace `tal::nst`. Every call
copies what it needs under the module's lock and never blocks on D-Bus,
libnst or I/O; the ones marked `noexcept` never throw (`contained :783`,
counter `caller_exceptions`).

| call | when | what the module does | parameters defined in |
|---|---|---|---|
| `namespaceInit(type, processName, streaming)` | process start (existing call) | with `Streaming::On`: starts the worker thread and returns at once (`:348-465`); the worker then reads the catalog, creates the library and starts the settings read | – |
| `updateAggregateTelemetry(std::vector<TelemetryData>&)` | every poll (existing call) | per record with `definition` and `identity`: first sight registers the device (URN from the identity) and the sensor, later records queue the value; without the facts the record takes the legacy path (`updateRecord :1160`) | `TelemetryData::definition`: "Sensor and knob identity"; `::identity`: "Device identity" |
| `describeDevice(identity, DeviceInfo{id, modelName, serialNumber}) noexcept` | whenever the producer holds a fact, before or after the first value | overlays the device detail (empty keeps), applies it at the first bind or re-announces the bound sensors with one debounced manifest (`:842`, `:2009`) | `DeviceInfo`: "Device detail" |
| `registerKnob(devicePath, interface, propName, KnobMeta{definition, identity, anchorPath}, apply, post) noexcept` | once per writable value, at its creation; the key is the real D-Bus property the knob's write changes ("Producer: knobs") | announces the knob (held until the identity is known), runs `apply` through `post` on the producer's loop on each request (`:2664`, `nst_knobs.cpp:369`); false = refused, counted and logged by reason ("Errors and recovery") | `KnobMeta::definition`: "Sensor and knob identity"; `::identity`, `::anchorPath`: "Producer: knobs" |
| `unregisterTelemetry(devicePath, interface, propName) noexcept` | a sensor object is destroyed | withdraws the key; the device goes when its last sensor and knob are gone (`:797`, `workerRemoveDevice :1973`) | – |
| `unregisterKnob(devicePath, interface, propName) noexcept` | a knob object is destroyed | withdraws the knob (`:2788`) | – |
| `nstDevices() noexcept`, `nstDevice(identity) noexcept` | whenever the producer wants the read-out (any thread) | snapshot of every device with a registration: identity, schema id, URN, detail as sent, catalog revision, sorted sensor ids, announced knobs (`readoutsLocked`) | `DeviceReadout`, `KnobReadout`: "Device read-out" |
| `onNstDeviceChanged(cb, post) noexcept` | once, after `namespaceInit`, when the producer can publish | stores the one subscriber and replays every current device; afterwards one callback per changed device through `post`, `removed` on the last withdrawal (`publishReadouts`) | `DeviceReadoutChanged`: "Device read-out" |

This is the whole producer-facing API. Registration of a value has no
call: it happens at the value's first sight. `NstModule::registerTelemetry`
(`tal_nst.hpp:356-364`) exists for the module tests and hand-registered
modules; it is not on `TelemetryAggregator`.

## Producer: sensors

Every nvidia-tal call a producer makes for its sensors, in order. Two of
them it already made before NST; the NST part is the two fields on the
record and one withdrawal call.

| when | call (`tal::TelemetryAggregator`) | NST part |
|---|---|---|
| process start | `namespaceInit(type, processName, streaming)` | pass `tal::Streaming::On`; the NST module is created and started with the others when nvidia-tal is built with NST, the process is a producer and it asked for streaming. With `tal::Streaming::Off` the module is not created: no worker thread, no library session, every NST call inert |
| sensor creation | no call | the producer looks up the generated constant of the value (`tal::nst::<schema>::<sensor>` from `<nst/definitions.hpp>`, one `const tal::nst::Definition*`) and keeps a reference to the device the value belongs to |
| every poll, first and later alike | `updateAggregateTelemetry(std::vector<TelemetryData>&)` | each record carries `definition` and `identity` (below); a record without them is not a NST value. The producer does nothing different on the first poll: the module registers the device and the sensor from the first record that carries both facts (first sight) and only queues the value on later ones |
| every poll | `updateTelemetry(devicePath, interface, propName, ...)` (single-value form) | none for registration: this form carries no facts; it queues a value only for a key already registered (`:873-927`) |
| sensor object destroyed | `unregisterTelemetry(devicePath, interface, propName)` | withdraws the key; only a producer that rebuilds its objects at run time calls it, after flushing the pending batch |

The two fields are the trailing members of `tal::TelemetryData`
(`common/utills.hpp:49,65`), appended after `timestamp` so an eight-field
positional initializer compiles unchanged and reads "not a NST value":

```c++
const tal::nst::Definition* definition = nullptr; // null: not a NST value
std::string_view identity = {};              // device identity; empty: not discovered yet
```

A producer hands a value over once, on the record every module gets, in
the unit of its D-Bus property. Where that unit is not the unit of the
catalog row (a GPU clock frequency is megahertz on D-Bus and hertz in the
catalog; an accumulated utilization duration is nanoseconds on D-Bus and
seconds in the catalog), the property is listed in
`common/dbus_units.json` and the module converts the value for the stream
(below); the producer makes no second record and no conversion of its
own.

`identity` is the device identity text ("Device identity" above), as the
producer stores it. A record with a definition but an empty identity is
dropped (device not discovered yet) and counted `updates_no_identity`
(`:1179-1185`); the stream starts with the first record that carries both.

### Period of a value

A third, optional trailing member states how often the producer updates
the value:

```c++
uint32_t periodMs = 0; // producer's update period in ms; 0: not stated
```

It is the producer's own polling fact for the sensor: the cycle time for a
sensor read on every cycle, the refresh limit for a sensor read in turn.
The module does not act on it and does not send it (libnst's `SensorInfo`
has no period); it keeps it with the registration and reports it in the
device read-out as `sensorPeriodsMs`, one entry per entry of `sensorIds`,
same order. A record that states a period other than the registered one
updates it (the latest stated wins; a record that states none leaves it)
and yields a read-out callback, one for every change made before the
worker rebuilds the read-out; the registration and the wire are untouched.
nvidia-tal is a static library, so each producer carries its own copy of
the module: one that is not rebuilt against this header keeps working and
states no period. The catalog `period` of the row stays the default
of the device type; this value is what this producer does on this image.

### Lifetime of the identity view

`identity` is a view into a buffer the producer owns. The view is taken
when the producer builds the record and consumed when the batch reaches
`updateAggregateTelemetry`, so the buffer must outlive that call: a
producer flushes its pending batch before it destroys or reassigns the
buffer (typical patterns: the identity is assigned once at discovery after
a flush, or copied into each sensor at creation and flushed in its
destructor). The module copies the identity at first sight (`metaFrom
:1036-1045`) and compares the view's content on every record (`sameIdentity
:1047-1057`); it never keeps the view. Content, not the pointer:
`std::string` assignment of an equal-length value reuses the buffer, so an
unchanged `data()` does not mean an unchanged identity (tests
`SameIdentityInAnotherBufferIsNotARebind`,
`SameBufferWithChangedContentIsARebind`).

## Producer: knobs

For a knob (a writable value the producer exposes) the
producer calls `registerKnob` once with
`KnobMeta{&tal::nst::<schema>::knobs::<name>, identity, anchorPath}` and
its setter bridge. The key `(devicePath, interface, propName)` is a real
D-Bus triple of the producer: the property of the knob's object whose value
the knob's write changes (nsmd: `Control.Power.Persistency`
`PersistentPowerLimit` for a persistent power limit, `OneShotPowerLimit` for
a one-shot one; pldmd: the effecter's `Control.Power.Cap` `PowerCap`), never
a synthetic name. The module never reads the key; it names the knob in
log lines (the read-out carries the catalog knob name, not the key). A
knob key may equal a telemetry record key: knobs (`knobRegs_`) and
telemetry registrations (`registry_`) are separate maps, and the read-out
lists the two separately (`sensorIds`, `knobs`). `identity` may be empty at declaration (a producer may
declare knobs from static configuration, before the device is discovered):
the knob is then held until a record of its anchor carries the identity
(`:2689-2709`). `anchorPath` is the object path whose fed records carry
this device's identity; empty means the knob's own path (`:2695-2697`). A
GPU power cap knob shares its path with fed power-limit values and needs no
anchor; the base power knob's path is never fed, its anchor is the device's
inventory object path.

Held knobs bind when a record of their anchor path first carries an
identity (`registerRecordLocked :1083-1097` calls
`bindKnobsOnAnchorLocked :1120`) and rebind when the anchor's identity
changes (`:1134-1149`). A knob declared with an identity binds at once
(`mapKnobLocked :2725`), or is held in `pendingKnobs_` while the catalog
loads (`:2710-2719`). The knob's `DeviceLocator.uuid` is the device identity
as 16 UUID bytes (the first 16 bytes of its SHA-256 for non-UUID text),
index omitted; see "Device identity" for how it relates to the URN.

On a request the library's actuation thread posts the setter onto the
producer's loop through the `post` the producer supplied and waits at most
10 s (`kApplyTimeout` `tal_nst.hpp:799`, `nst_knobs.cpp:446-482`). The
setter must call `done(status)` exactly once; a second request while one is
in flight is refused (`:397-407`); the knob stays busy until `done()` even
after the wait timed out (`:479-482`, test `TimeoutKeepsKnobBusyUntilDone`).

On destruction of a knob object the producer flushes the pending batch and
calls `unregisterKnob`.

## Adding a sensor, knob or device type

Edit the catalog sources (`../../catalogue/src/devices/<type>.json`, the
offset ledger is written by the merge tool), rebuild, and the new constant
appears in `<nst/definitions.hpp>`; the producer then sets it on the
records of that value (one line in its rule) or declares the knob. The
rules for growth without breaking existing ids are in
`../../catalogue/ADDING.md` and `COMMON_SENSOR_TYPES.md`. A new device type
also needs its identity evaluated ("Device identity") and its detail rules
in `nst_detail.cpp` (fallback, whether the serial is sent).

## Observability

Counters: `STATISTICS.md` lists every `nst.*` counter and what increments
it; the names are the ones in `statistics()` (`:1364-1420`). The paths to
look for: first sight `nst.first_sight_registered`, rebind
`nst.rebinds`, refusals `nst.identity_refused`, `nst.duplicate_identity`,
`nst.registrations_refused_permanent`, `nst.unmapped`, detail
`nst.detail_updates`, failures `nst.failures`, read-out
`nst.readout_updates`, `nst.readout_callbacks`,
`nst.readout_post_failed`. Log lines (all prefixed `NST:`), in the order they
appear on a healthy start:

- `schema database <path> loaded for <proc> (catalog <rev>, <n> schemas
  in this build); <k> registrations held during the read` (`:1699`), then
  `libnst <ver> ready for <proc>, inactive` (`:442`), then `config
  applied: ...` (`:2539`);
- `device <identity> registered as <schema> (schema 0x.., device 0x..)`
  at the first value of a device (`:1815`); `sensor <name> registered
  (schema 0x.., sensor <id>)` per value, at debug level (`:1887`, not shown
  at the default journal level);
- `device <identity> described by the producer: id ..., model ..., serial
  ...` when a describe changes a bound device (`:2040`; a describe before
  the bind is silent and shows in the first manifest);
- `knob announced <path> <prop> as <name> (type <n>)` per knob (`:2877`),
  or `knob <path> <prop> (<name>) registered, not announced` (`:2844`);
- `read-out subscriber replaced: one subscriber per process, ...` when a
  second `onNstDeviceChanged` call replaces the first; `read-out
  subscription cleared` on an empty callback (`onNstDeviceChanged`);
- once a minute, `producer batches <n>: <=100us ..., max ... us`
  (`reportBatchTimes :985`).

Trouble signs: `schema database ... not loaded ...; module inactive`
(`:1709`), `settings bus unavailable` (`:248`), `<path> <iface> <prop>
refused: wire identity ... is already registered by ...` (`:732-744`, two
keys with one identity and offset), `device identity collides with another
device` (`:687-689`), `<proc> was built against catalog <a> but the installed
schema database is <b>` (`:1598-1604`, daemon and database from different
builds), `<n> consecutive failures, streaming suspended, recovery in <s> s`
(`:2945-2953`, gateway unreachable; the module re-arms after 5 s, doubling
to 300 s, "Errors and recovery"), `re-armed after <n> consecutive failures`
(`:2551`), `knob <path> <prop> request refused: an earlier request is still
running` (`nst_knobs.cpp:404`), `endpoint '...' rejected: only numeric
udp://host:port` (`:2438`), `read-out: <n> change callback(s) not posted
to the producer's loop: ...` (`publishReadouts`, the producer's `post`
threw). The read-out ("Inside the module") shows per device the URN, the
detail as sent and the live registrations, on the producer's D-Bus objects
or through `nstDevices()`.

## Compatibility

- A producer that never sets the two fields is unchanged: its records take
  the legacy path and the module ignores them (`:1170-1178`).
- A nvidia-tal built without NST still carries the fields and the
  `Definition` type; producers compile either way and their NST code is
  gated on the generated header.
- The producer's compiled-in catalog revision rides on every
  `Definition`; the module compares it once with the installed database and
  logs a mismatch (`checkRevisionLocked :1059-1081`), and the offset/name
  guard refuses a value whose row moved (`:662-677`). Hot-swapping one of
  the two is detected, not silently wrong.
- nvidia-tal no longer depends on phosphor-dbus-interfaces: the
  read-out is a library API, and the `Telemetry.Nst.Device` binding is
  compiled by the producer that publishes it. A producer that does not subscribe publishes nothing; the
  module-served objects under `/xyz/openbmc_project/telemetry/nst/devices`
  and the `xyz.openbmc_project.Telemetry.Zapp.<process>` name are gone.

## Tests

`lib/nst/test` holds the four test programs ("How to run the tests"
above): `nst_module_test` (the record state machine, describe before and
after the bind, the per-schema serial rule, held and bound knobs through
the module, failure and recovery over a fake library, settings over a fake
source, the statistics snapshot, the absence of any device D-Bus read, the
read-out snapshot, replay, coalescing, removal and threading through a
recording `post`), `lib/test/tal_utest.cpp` (the three read-out calls on
the aggregator before and after `namespaceInit`),
`nst_knobs_test` (the knob core driven from a second thread) and
`nst_settings_test` (the reply parser, the read chain over a scripted
bus and the endpoint composition) and
`nst_wire_schema_test` (the wire-schema guard over the real library, see
"Wire-schema guard"). They load the schema database this build generated. The catalog has its own
validator (`catalogue/tools/validate.py`). The invariant-to-test table is
under "How to review this change".

## Wire-schema guard

`nst_wire_schema_test` fails when the libnst pin changes the bytes our
producers put on the wire. It runs the real library over a loopback UDP
socket, decodes the manifest and readings datagrams with its own FlatBuffers
reader and compares the layout (container header, payload ids, table slots,
union tags, field widths, enumerator values, the UUIDv8 bits in the URN)
with the layout recorded for zapp main `8118c782` (unchanged since; the
test names no library revision, it prints the installed library's version
on a mismatch); it also fingerprints
the installed API header and the vendored schema-database files, and checks
that the pinned library loads the schema database this build generated.

Why: on 18 Nov 2026 dcgm/streaming-telemetry/zapp!365 moved the
float32/float64 union tags, shrank
`interval_ms` and inserted a `Sensor` field without bumping the container
version; the collector decoded floats as bytes and no manifest, and the
integration suite was the first to notice. With the guard the libnst pin
bump fails the unit tests instead, each failure printing one sentence that
names the element and points at `WIRE_TYPES.md`.

Re-baseline only after the NST spec revision that carries the change is
confirmed and the collector pin that decodes it is confirmed; the procedure
(golden constants, the printed API fingerprint, the vendored-file hashes,
PROVENANCE) and the inventory of every guarded element with its status are in
`WIRE_TYPES.md`, "Wire-format change detection". Consult the collector owners
(NST team, gateway and aggregator) and record the spec revision before
changing a constant.

## Configuration constants

All in `lib/include/tal_nst.hpp`; none is configurable at run time.

| constant | value | where it acts |
|---|---|---|
| `kPacketSize` | 1180 bytes (`:278`) | libnst `TRANSPORT_PACKET_SIZE`, set at each endpoint change (`:2461-2462`); the manifest must fit in it (`:266-277`, a known gap) |
| `kManifestInterval` | 300 000 ms | the module's periodic manifest round, counted from the end of the last round (`workerManifestStep`); libnst `MANIFEST_AUTO_SEND` is false and `MANIFEST_INTERVAL_MS` is not set |
| `kManifestActivationRepeats` | 1000, 3000, 10 000 ms | the manifest round again, this long after an activation (`armNextManifestRound`) |
| `kManifestDebounce` | 1000 ms | the settle before the manifest round of a change (`armManifest`) |
| `kManifestChunkSensors` | 128 entries | the most one manifest part names and the most one timer tick sends (`workerManifestStep`) |
| `kManifestGap` | 20 ms | between two ticks of a manifest round (`workerManifestStep`) |
| `kDispatchFallback` | 200 ms (`:285`) | values added without a batch end are dispatched after this delay (`:1921`, `:2162`) |
| `kMaxConsecutiveFailures` | 10 (`:286`) | failures before a suspension (`:2940`) |
| `kRecoveryInitial`, `kRecoveryMax` | 5000 ms, 300 000 ms (`:287-288`) | recovery timer, doubling (`:2954`, `:2291`) |
| `kQueueCapacity` | 8192 items (`:289`) | the producer-to-worker value queue, drop-oldest (`:1275-1279`, `:914-918`) |
| `kLogRateLimit` | 60 000 ms (`:290`) | one failure line per kind per minute (`shouldLog :2967`) |
| `kSettingsRetry` | 5000 ms (`:291`) | retry of a failed settings read (`:2629`, `:2643`) |
| `kApplyTimeout` | 10 000 ms (`:799`) | the wait for a knob setter's `done()` (`:437`) |
| `kSlotShift`, `kMaxSensorId`, `kMaxSlot` | 8, 0xFFFF, 0xFF (`:303-306`) | sensor id layout caps (design cap L9), checked before the shift (`:692-732`) |

## Inside the module

### What the module does with a record

`NstModule::updateRecord` (`:1160-1284`) runs on the producer thread under
the registry lock only: no D-Bus, no file I/O, never a log per record
(refusal lines are composed under the lock and written after it), and no
libnst call with one exception, the in-memory schema database lookup that
resolves a sensor row at a key's first sight (`SchemaDatabase::FindSensor`,
a flatbuffer read, once per key, `:627`):

| record | state | action | counter |
|---|---|---|---|
| `definition == nullptr` | key unknown | dropped (not a NST value) | `updates_unregistered` |
| `definition == nullptr` | key registered through `registerTelemetry` (module-internal entrance, tests and hand-registered modules) | value queued | `updates` |
| `identity.empty()` | any | dropped before any lookup (device not discovered) | `updates_no_identity` |
| facts set | key unknown, catalog loading | held with its value, mapped when the catalog is in (`:1196-1220`) | `accepted_before_catalogue` |
| facts set | key unknown, catalog unloaded or missing | dropped, counted once per key (`:1221-1227`) | `unmapped` |
| facts set | key unknown, catalog loaded | registered from the record (catalog row, SHA-256 of the identity, wire id, one worker post); the value waits for the library reading (`registerRecordLocked :1083`) | `first_sight_registered`, `registered` |
| facts set | key known, same identity content | value queued | `updates` |
| facts set | key known, other identity | old registration withdrawn, key registered again (device swap, `rebindLocked :1099`); the old device is removed once its last sensor and knob are gone | `rebinds`, `devices_removed` |
| `rc != 0` or NaN | registered | registration kept, no value (`valueOf :1022`) | `nan_skipped` |
| value, reading not yet acquired | registered | the latest value is kept per key and added once the reading exists (`:1265-1272`, `workerRegister :1895-1928`) | `updates_not_ready`, `pending_flushed` or `pending_dropped` |
| value, queue full | registered | oldest item dropped (`:1275-1279`) | `updates_dropped` |

**Unit of the D-Bus property.** `common/dbus_units.json` lists the D-Bus
properties whose unit is not a unit of the wire, and the generated header
tabulates them with the wire unit each converts to and the factor
(`tal::nst::dbus_units`). At a key's first sight the module looks the
record's own interface and property up in that table
(`nst_catalogue::dbusUnit`): a listed property whose unit converts to the
unit of the catalog row takes the factor (`Registration::scale`), and
every value of that key is multiplied by it where it goes to the library.
A listed property handed over with a row of another unit is streamed as
it is and said once in the journal. A property that is not listed is in
the unit of its row. Shared memory and SMBus see the record unchanged.

A first sight the catalog refuses (unknown row, retired row, duplicate
wire identity, cap violation, identity collision) is counted and logged
once; later records of that key with that identity are plain
`updates_unregistered` (`refusedKeys_`, `:1188-1193`); another identity
tries again. The producer's compiled-in catalog revision rides on the
`Definition` and is compared once per process with the installed schema
database (`revision_mismatch`, logged once); the offset/name guard stays the
hard stop.

### Device read-out

The module serves nothing on D-Bus. It exposes what it has registered per
device as a read API, and the producer publishes it on its own service
and tree, next to its inventory and sensor objects (nsmd: the interface
on the device's inventory object, served by `xyz.openbmc_project.NSM`;
pldmd: the CPU's inventory object, or
`/xyz/openbmc_project/telemetry/nst/devices/<uuidv8 with - as _>` under
`xyz.openbmc_project.PLDM`). bmcweb finds the objects by interface through
the object mapper, any service, any path. The owning service names the
producer; the interface has no `Producer` property. One interface,
`com.nvidia.Telemetry.Nst.Device`: `SchemaId`, `DeviceUUIDv8`,
`DeviceId`, `SensorIds`, `Knobs` (knob type and locator index per knob;
the catalogue knob name stays in the module, for its journal lines).

The API (`tal.hpp`; types in `nst/types.hpp`, namespace `tal::nst`):

- `nstDevices()` and `nstDevice(identity)`: snapshots, any thread
  (`readoutsLocked` under `mutex_`). One `DeviceReadout` per device with a
  registration (a sensor in `registry_` or an announced knob in
  `knobRegs_`): `identity` (the producer's own key), `schemaId`,
  `deviceUuidv8` (the URN), `deviceId` = `DeviceDetail.id` as sent, the
  join key to the device's Redfish resource (on VR: GPU, the Chassis UUID;
  CPU, the serial; a device not yet described, its identity text; not the
  URN's device_id), `serialNumber` = `DeviceDetail.serial_number` as sent
  (empty for a schema that sends none), `catalogueRevision`, sorted
  `sensorIds`, `sensorPeriodsMs` (the period the producer stated for each
  sensor id, same order; 0 = not stated), and `knobs` (announced knobs only: `type` as the spec
  spells it, `locatorIndex` 0xFFFFFFFF, `name` the catalog knob name).
  `schemaId`, `deviceUuidv8`, `deviceId`, `sensorIds` and `knobs` are the
  properties of `Telemetry.Nst.Device`; `serialNumber`,
  `catalogueRevision` and `sensorPeriodsMs` the module knows but the
  producer does not publish.
- `onNstDeviceChanged(cb, post)`: one subscriber per process. The worker
  recomputes the readouts after every manifest-changing event (device or
  sensor registered or removed, detail changed, knob announced or
  withdrawn, catalog loaded), diffs them against what the subscriber was
  last told and hands one callback per changed device to the producer's
  `post`, removals first, outside `mutex_` (`publishReadouts`); the
  callback runs on the producer's loop, never on the worker. A device
  appearing yields one callback with complete lists: the sensor path
  publishes after the 1 s manifest debounce, so a device's sensors fed in
  one batch arrive together; a knob announced later is one more callback
  with the full lists. `removed == true` carries the last readout
  reported, so the producer finds its object by `identity`. On subscribe
  the worker forgets what was told and replays every current device, in
  order with later changes. A second call replaces the first subscriber
  (one log line; a callback already handed to the old `post` still runs).
  An empty `cb` or `post` clears the subscription. A `post` that throws is
  counted (`nst.readout_post_failed`), logged, and the device is reported
  again at the next change. Subscribe after `namespaceInit`: before it
  there is no module to hold the subscription and the call is logged and
  dropped. No callback is made during or after the module's shutdown; the
  producer's objects go with its process.

Counters: `nst.readout_updates` (recomputations), `nst.readout_callbacks`
(callbacks handed to `post`), `nst.readout_post_failed` (STATISTICS.md).

### Participant read-out

The second thing the producer publishes for the module is its lifecycle:
one object with `com.nvidia.Telemetry.Nst.Participant` (PDI, OEM
namespace), Role `Producer`, Name the daemon's (`nsmd`, `pldmd`), on the
producer's own service at `/xyz/openbmc_project/telemetry/nst/participant`.
It is the one interface every NST participant has (the gateway publishes
it too), so every participant can be found by this interface name alone;
the settings object stays the only configuration contract, and the
interface has no method. The producer publishes the object as soon as it
starts (Stopped, LibraryNotReady), before the module exists, so a
participant is never invisible. The module serves nothing on D-Bus; the
API (`tal.hpp`, types in `nst/types.hpp`):

- `nstParticipant()`: snapshot (`participant_` under `mutex_`), any thread.
  `state` is one of the PDI's three states, `reason` one of its Reason
  members and `connected` whether the link is up, derived on the worker
  after every flag publish (`participantNow`):

  | Module | `state` | `reason` | `connected` |
  |---|---|---|---|
  | no library yet | `Stopped` | `LibraryNotReady` | false |
  | library create threw or returned null, or the worker ended and released it | `Failed` | `LibraryLost` | false |
  | no settings reply applied yet (a failed read is retried and stays here) | `Stopped` | `SettingsNotRead` | false |
  | `Enabled` false | `Stopped` | `Disabled` | false |
  | Transport not UDP | `Failed` | `TransportNotAllowed` | false |
  | Port 0 | `Failed` | `InvalidConfiguration` | false |
  | the library rejected the configuration (checked before the destination: a rejected endpoint never became the module's) | `Failed` | `InvalidConfiguration` | false |
  | no destination while enabled | `Failed` | `InvalidConfiguration` | false |
  | active, sends succeeding | `Running` | `None` | true |
  | suspended after consecutive failures, or a Dispatch failing since the last success | `Running` | `None` | false |

  The module retries by itself; there is no Degraded state: a link failure
  is `Running` with `connected` false. `reason` is `None` only while
  `Running`. `IngressUnavailable` is the gateway's reason for an ingress
  it could not bind; a producer never derives it.
- `onNstParticipantChanged(cb, post)`: one subscriber per process; the
  current read-out is replayed once through `post` on subscription (a
  change already handed to the same subscriber is not posted again), then
  one callback per change of state, reason or connected, outside `mutex_`,
  never on the worker (`publishParticipant`). An unchanged recomputation
  delivers nothing.

The way out of `Failed` is the settings object: a change to it is read on
the worker and applied like any other (`workerSettingsRead` ->
`workerSettingsReply` -> `workerApplyConfig`); a configuration the
library rejected is tried again on the next read.

### Threads

Producer threads touch the registry under `mutex_`, the value queue under
`queueMutex_` and the atomic `streamable` flag; `describeDevice` copies its
strings under `mutex_` and posts one worker job. Everything else, every
libnst call, the settings read and every timer, runs on the module's
worker thread; the knob setter and the read-out callbacks run on the
producer's loop through the producer's `post` ("Architecture" above for
the lock order). A
blocking send, a slow settings service or a missing catalog therefore
never stalls the producer's loop (tests
`ProducerIsNeverBlockedOrThrownAtByALibraryThatMisbehaves`,
`BlockedLoggingNeverHoldsTheProducerLock`).

## Known gaps

Recorded limitations of this change; none is hidden in the code.

- **Endpoint change against in-flight values.** On a live `Endpoint`
  rewrite (`Address` or `Port` changed while enabled), `workerApplyConfig`
  flushes what the library holds to the old endpoint before re-pointing
  (`flushPending :2358`, called at `:2451`), but values already in the
  module's own queue (`queue_`) at that moment are drained afterwards and
  sent to the new endpoint. Reachable only through a live endpoint rewrite;
  the disable/enable path drains nothing to a new endpoint. Not fixed in
  this change.
- **Sensor id layout cap.** The catalog design caps the sensor id at
  0xFFFF (255 child parts, bases below 0x10000) although the wire carries
  an int32 (`tal_nst.hpp:296-306`, `WIRE_TYPES.md`). A row or slot above
  the cap is refused at registration (`:692-732`), never streamed under a
  wrong id.
- **Packet size in code.** `kPacketSize` 1180 was measured against
  the BMC relay's QUIC minimum path MTU and belongs in configuration, not
  code (`tal_nst.hpp:266-278`). It is a constant in this change.
- **Identity hash provisional.** The derivation of `device_id` from
  the identity text (SHA-256, low 62 bits, big-endian) and the text
  normalization are documented as provisional pending the NST team's
  confirmation (`nst_identity.hpp:59-69`).
- **Revision sidecar.** libnst has no revision accessor, so the installed
  database's revision is read from the `.revision` file beside the `.bin`
  (`lib/gen/nst/meson.build`, `:1580-1604`); without the file the module
  assumes its own build's revision and warns (`:1588-1593`).
