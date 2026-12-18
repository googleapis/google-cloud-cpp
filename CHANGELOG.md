# Changelog

**NOTE**: [Future Breaking Changes](/doc/deprecated.md) lists anticipated
breaking changes in the upcoming 4.x release. This release is scheduled for
2027-12 or 2028-01.

**NOTE**: Please refer to the [V3 Migration Guide](/doc/v3-migration-guide.md) 
for details on updating existing applications using v1.x.y or v2.x.y.

## v3.16.0 - TBD

## v3.15.0 - 2026-12

### New Libraries

We are happy to announce the following GA libraries. Unless specifically noted,
the APIs in these libraries are stable, and are ready for production use.

- [Agent Registry Endpoint API](/google/cloud/agentregistryendpoint/README.md)
- [Universal Ledger API](/google/cloud/universalledger/README.md)

### Removed Libraries

- The `beyondcorp` client library has been removed because the BeyondCorp AppConnections, AppConnectors, and AppGateways services have been turned down.

### [BigQuery](/google/cloud/bigquery/README.md)

- fix(bigquery): encode REST request path segments ([#16790](https://github.com/googleapis/google-cloud-cpp/pull/16790))

### [Bigtable](/google/cloud/bigtable/README.md)

- fix(bigtable): ensure metrics exporter honors ud ([#16752](https://github.com/googleapis/google-cloud-cpp/pull/16752))
- fix(bigtable): preserve ReadRows boundary errors ([#16660](https://github.com/googleapis/google-cloud-cpp/pull/16660))
- fix(bigtable): unlock batcher before set_value ([#16659](https://github.com/googleapis/google-cloud-cpp/pull/16659))
- fix(bigtable): deduplicate nested SQL MAP keys ([#16655](https://github.com/googleapis/google-cloud-cpp/pull/16655))
- fix(bigtable): honor cancel in AsyncBulkApply ([#16648](https://github.com/googleapis/google-cloud-cpp/pull/16648))
- fix: preserve streaming RPC error status on retry timeout and incomplete rows ([#16616](https://github.com/googleapis/google-cloud-cpp/pull/16616))

### [OpenTelemetry](/google/cloud/opentelemetry/README.md)

- fix(opentelemetry): export non-monotonic SumPointData as GAUGE ([#16810](https://github.com/googleapis/google-cloud-cpp/pull/16810))

### [Pub/Sub](/google/cloud/pubsub/README.md)

- fix(pubsub): ensure universe domain is honored by all pubsub option resolution ([#16730](https://github.com/googleapis/google-cloud-cpp/pull/16730))

### [Spanner](/google/cloud/spanner/README.md)

- fix(spanner): ensure GrpcCredentialsOption is preserved when set ([#16731](https://github.com/googleapis/google-cloud-cpp/pull/16731))
- fix(spanner): compare FLOAT32, INTERVAL, UUID ([#16728](https://github.com/googleapis/google-cloud-cpp/pull/16728))
- fix(spanner): use txn ID on inline-begin restart ([#16677](https://github.com/googleapis/google-cloud-cpp/pull/16677))
- fix(spanner): rerun after BeginTransaction abort ([#16673](https://github.com/googleapis/google-cloud-cpp/pull/16673))
- fix: preserve streaming RPC error status on retry timeout and incomplete rows ([#16616](https://github.com/googleapis/google-cloud-cpp/pull/16616))

### [Storage](/google/cloud/storage/README.md)

- fix(storage): validate bucket and object names for signed URLs and V4 POST policies ([#16811](https://github.com/googleapis/google-cloud-cpp/pull/16811))
- fix(storage): use IamEndpointOption for the gRPC IAM channel ([#16795](https://github.com/googleapis/google-cloud-cpp/pull/16795))
- docs(storage): warn to use V4 instead of legacy V2 signed URLs ([#16794](https://github.com/googleapis/google-cloud-cpp/pull/16794))
- docs(storage): warn to migrate from legacy V2 to V4 signed URLs ([#16793](https://github.com/googleapis/google-cloud-cpp/pull/16793))
- fix(storage): only time out active bidi reads ([#16780](https://github.com/googleapis/google-cloud-cpp/pull/16780))
- fix(storage): format log_bucket as resource name ([#16779](https://github.com/googleapis/google-cloud-cpp/pull/16779))
- fix(storage): finalize only on last upload chunk ([#16778](https://github.com/googleapis/google-cloud-cpp/pull/16778))
- fix(storage): parse gRPC project number as int64 ([#16777](https://github.com/googleapis/google-cloud-cpp/pull/16777))
- fix(storage): validate prewarmed range hashes ([#16776](https://github.com/googleapis/google-cloud-cpp/pull/16776))
- fix(storage): normalize initial read range limit ([#16775](https://github.com/googleapis/google-cloud-cpp/pull/16775))
- fix(storage): handle pending Read in AsyncReader ([#16769](https://github.com/googleapis/google-cloud-cpp/pull/16769))
- fix(storage): use EncodePath for REST request paths ([#16760](https://github.com/googleapis/google-cloud-cpp/pull/16760))
- fix(storage): use ALTS for Compute Engine credentials on DirectPath endpoints ([#16759](https://github.com/googleapis/google-cloud-cpp/pull/16759))
- fix(storage): cancel ReadRange in ObjectDescriptorReader::Cancel() ([#16758](https://github.com/googleapis/google-cloud-cpp/pull/16758))
- fix(storage): release ObjectDescriptorImpl::mu_ before notifying ranges in OnFinish ([#16749](https://github.com/googleapis/google-cloud-cpp/pull/16749))
- fix(storage): make resumable upload stream output consistent with CreateHmacKeyResponse ([#16745](https://github.com/googleapis/google-cloud-cpp/pull/16745))
- fix(storage): close pending streams in ObjectDescriptorImpl ([#16736](https://github.com/googleapis/google-cloud-cpp/pull/16736))
- fix(storage): avoid use-after-free in AsyncWriterConnectionImpl ([#16729](https://github.com/googleapis/google-cloud-cpp/pull/16729))
- fix(storage): align gRPC parsers with REST object retention fields ([#16719](https://github.com/googleapis/google-cloud-cpp/pull/16719))
- fix(storage): validate resumable upload session URL origin in REST stub ([#16718](https://github.com/googleapis/google-cloud-cpp/pull/16718))
- feat(storage): add enterprise storage classes ([#16717](https://github.com/googleapis/google-cloud-cpp/pull/16717))
- fix(storage): gate default DirectPath endpoint on ALTS-capable credentials ([#16711](https://github.com/googleapis/google-cloud-cpp/pull/16711))
- fix(storage): propagate client options to the gRPC metrics exporter ([#16708](https://github.com/googleapis/google-cloud-cpp/pull/16708))
- fix(storage): make EncryptionKey stream output consistent with CreateHmacKeyResponse ([#16707](https://github.com/googleapis/google-cloud-cpp/pull/16707))
- fix(storage): honor GrpcCredentialOption ([#16694](https://github.com/googleapis/google-cloud-cpp/pull/16694))
- fix(storage): restore emulator credentials ([#16687](https://github.com/googleapis/google-cloud-cpp/pull/16687))
- feat(storage): add OTel metrics feature gate options and env vars ([#16637](https://github.com/googleapis/google-cloud-cpp/pull/16637))
- fix(storage): make OpenStream and OpenObject cancellation-safe ([#16613](https://github.com/googleapis/google-cloud-cpp/pull/16613))

### [Common Libraries](/google/cloud/README.md)

- fix(rest): validate outbound HTTP headers ([#16820](https://github.com/googleapis/google-cloud-cpp/pull/16820))
- fix: validate external account URLs and WIF hosts ([#16808](https://github.com/googleapis/google-cloud-cpp/pull/16808))
- fix: align DirectPath GDU and OTel export checks ([#16800](https://github.com/googleapis/google-cloud-cpp/pull/16800))
- fix(grpc): validate universe domain and null SA ([#16799](https://github.com/googleapis/google-cloud-cpp/pull/16799))
- fix(rest): harden universe domain checks ([#16792](https://github.com/googleapis/google-cloud-cpp/pull/16792))
- fix(common): avoid friend ADL on Options ([#16789](https://github.com/googleapis/google-cloud-cpp/pull/16789))
- fix(oauth2): set GDU universe domain on P12 keys ([#16788](https://github.com/googleapis/google-cloud-cpp/pull/16788))
- fix(oauth2): unify REST universe domain checks ([#16787](https://github.com/googleapis/google-cloud-cpp/pull/16787))
- fix(oauth2): validate REST IAM universe domain ([#16783](https://github.com/googleapis/google-cloud-cpp/pull/16783))
- fix(rest): default LRO endpoint to EndpointOption ([#16781](https://github.com/googleapis/google-cloud-cpp/pull/16781))
- fix(auth): Removed support for the non-standard GOOGLE_GCLOUD_ADC_PATH_OVERRIDE environment variable ([#16774](https://github.com/googleapis/google-cloud-cpp/pull/16774))
- fix(auth): reject non-GDU authorized_user on gRPC transport ([#16772](https://github.com/googleapis/google-cloud-cpp/pull/16772))
- fix(auth): ensure gRPC transport auth impersonation honors universe domain ([#16766](https://github.com/googleapis/google-cloud-cpp/pull/16766))
- fix(oauth2): reject P12 and OAuth in non-GDU ([#16761](https://github.com/googleapis/google-cloud-cpp/pull/16761))
- fix(oauth2): fail closed on universe_domain ([#16757](https://github.com/googleapis/google-cloud-cpp/pull/16757))
- fix(common): cancel active watchdog timers in AsyncStreamingReadWriteRpcTimeout ([#16748](https://github.com/googleapis/google-cloud-cpp/pull/16748))
- fix(oauth2): ensure universe_domain field is correctly parsed and used with impersonated sa creds ([#16727](https://github.com/googleapis/google-cloud-cpp/pull/16727))
- fix(common): make encryption key header output consistent with CreateHmacKeyResponse ([#16725](https://github.com/googleapis/google-cloud-cpp/pull/16725))
- fix(oauth): ensure iam credentials endpoint is consistent with universe domain ([#16699](https://github.com/googleapis/google-cloud-cpp/pull/16699))
- fix(rest): format longrunning endpoint honoring universe domain ([#16698](https://github.com/googleapis/google-cloud-cpp/pull/16698))

### [Google APIs interface definitions](https://github.com/googleapis/googleapis)

- This release is based on definitions as of [2026-11-26T21:25:35-08:00](https://github.com/googleapis/googleapis/tree/fc38bc195c0db21fbf363f2b6d824b191e7496d1)

## v3.14.2 - 2026-11

### [Bigtable](/google/cloud/bigtable/README.md)

- fix(bigtable): ensure directpath configuration honors UniverseDomain and custom endpoints ([#16705](https://github.com/googleapis/google-cloud-cpp/pull/16705))

### [Google APIs interface definitions](https://github.com/googleapis/googleapis)

- This release is based on definitions as of [2026-11-03T09:21:43-08:00](https://github.com/googleapis/googleapis/tree/57aa4dbce5d23b2115b2732b10dcb7ddc8e8698d)

## v3.14.1 - 2026-11

### Bazel

- chore: update gRPC to v1.85.4 ([#16701](https://github.com/googleapis/google-cloud-cpp/pull/16701))

### [Google APIs interface definitions](https://github.com/googleapis/googleapis)

- This release is based on definitions as of [2026-11-03T09:21:43-08:00](https://github.com/googleapis/googleapis/tree/57aa4dbce5d23b2115b2732b10dcb7ddc8e8698d)

## v3.14.0 - 2026-11

**BREAKING CHANGES**

- [Secret Manager](/google/cloud/secretmanager/README.md): In `google/cloud/secretmanager/v1`, the nested message `EnableManagedRotationRequest::CloudSQLSingleUserCredentials` was moved and renamed to `CloudSqlSingleUserCredentials`, and `EnableManagedRotationRequest`'s `oneof credentials` was renamed to `oneof credential`. This changes the signature of `SecretManagerServiceClient::EnableManagedRotation`.

### New Libraries

We are happy to announce the following GA libraries. Unless specifically noted,
the APIs in these libraries are stable, and are ready for production use.

- [App Lifecycle Manager API](/google/cloud/saasservicemgmt/README.md)
- [Design Center API](/google/cloud/designcenter/README.md)

### [Bigtable](/google/cloud/bigtable/README.md)

- fix(bigtable): fix DynamicChannelPool eviction ([#16650](https://github.com/googleapis/google-cloud-cpp/pull/16650))
- fix(bigtable): fix connectivity_error_count ([#16656](https://github.com/googleapis/google-cloud-cpp/pull/16656))
- fix(bigtable): forward Options in SampleRows ([#16654](https://github.com/googleapis/google-cloud-cpp/pull/16654))
- fix(bigtable): share OutstandingRpcs metric ([#16653](https://github.com/googleapis/google-cloud-cpp/pull/16653))
- fix(bigtable): honor RMW AppProfileIdOption ([#16652](https://github.com/googleapis/google-cloud-cpp/pull/16652))
- fix(bigtable): enforce batcher outstanding limit ([#16649](https://github.com/googleapis/google-cloud-cpp/pull/16649))
- fix(bigtable): handle empty RowRange::EndingAt ([#16647](https://github.com/googleapis/google-cloud-cpp/pull/16647))
- fix(bigtable): preserve options on plan refresh ([#16644](https://github.com/googleapis/google-cloud-cpp/pull/16644))
- fix(bigtable): deprecate no-op FailedMutation add ([#16646](https://github.com/googleapis/google-cloud-cpp/pull/16646))
- fix(bigtable): truncate 0xFF in PrefixRangeEnd ([#16645](https://github.com/googleapis/google-cloud-cpp/pull/16645))
- fix(bigtable): avoid CompletionQueue self-deadlock on query plan refresh ([#16634](https://github.com/googleapis/google-cloud-cpp/pull/16634))
- fix(bigtable): discard uncommitted SQL rows on stream resumption ([#16633](https://github.com/googleapis/google-cloud-cpp/pull/16633))

### [Storage](/google/cloud/storage/README.md)

- fix(storage): lock mutex before reading metadata in ObjectDescriptorImpl::Read ([#16625](https://github.com/googleapis/google-cloud-cpp/pull/16625))

### [Common Libraries](/google/cloud/README.md)

- fix(rest): enforce path encoding ([#16580](https://github.com/googleapis/google-cloud-cpp/pull/16580))

### [Google APIs interface definitions](https://github.com/googleapis/googleapis)

- This release is based on definitions as of [2026-11-03T09:21:43-08:00](https://github.com/googleapis/googleapis/tree/57aa4dbce5d23b2115b2732b10dcb7ddc8e8698d)

## v3.13.0 - 2026-11

### New Libraries

We are happy to announce the following GA libraries. Unless specifically noted,
the APIs in these libraries are stable, and are ready for production use.

- [Observability API](/google/cloud/observability/README.md)

### [Storage](/google/cloud/storage/README.md)

- fix(storage): use the preprod Interconnect authority and warn on other authorities ([#16605](https://github.com/googleapis/google-cloud-cpp/pull/16605))
- fix(storage): use TLS for default credentials with DirectPath over Interconnect ([#16599](https://github.com/googleapis/google-cloud-cpp/pull/16599))
- fix(storage): apply TransferStallTimeoutOption deadline to unary gRPC calls ([#16600](https://github.com/googleapis/google-cloud-cpp/pull/16600))
- fix(storage): gate async flush completion on sent offset instead of persisted_size ([#16596](https://github.com/googleapis/google-cloud-cpp/pull/16596))
- fix(storage): use storage-direct.googleapis.com authority for DirectPath over Interconnect ([#16584](https://github.com/googleapis/google-cloud-cpp/pull/16584))
- fix(storage): do not report DirectPath when gRPC falls back to DNS ([#16568](https://github.com/googleapis/google-cloud-cpp/pull/16568))
- feat(storage): add absl::Cord accessor to ReadPayload ([#16539](https://github.com/googleapis/google-cloud-cpp/pull/16539))
- fix(storage): require gRPC >= 1.85 for DirectPath over Interconnect ([#16556](https://github.com/googleapis/google-cloud-cpp/pull/16556))
- fix(storage): avoid use-after-free when callback destroys async writer ([#16555](https://github.com/googleapis/google-cloud-cpp/pull/16555))
- feat(storage): expose Object.finalize_time on ObjectMetadata ([#16558](https://github.com/googleapis/google-cloud-cpp/pull/16558))


### [Google APIs interface definitions](https://github.com/googleapis/googleapis)

- This release is based on definitions as of [2026-10-20T22:25:08-07:00](https://github.com/googleapis/googleapis/tree/14a161a98ef045be80c12ab69d924504a756f109)

## v3.12.0 - 2026-10

**BREAKING CHANGES**

- [Compute](/google/cloud/compute/README.md): Interface-based versioning (IBV) is now enabled, targeting Compute Engine API version `2026-09-01`. In this version, the `return_partial_success` field (`returnPartialSuccess` query parameter) has been removed from `List*` and `AggregatedList*` request messages, and `AggregatedList*` methods now always return partial results when a scope is unreachable (as if `return_partial_success` were set to `true`). For more details, see the [official announcement](https://docs.cloud.google.com/compute/docs/release-notes#September_29_2026).

### [Compute](/google/cloud/compute/README.md)

- feat(compute): update discovery doc and generate new services ([#16535](https://github.com/googleapis/google-cloud-cpp/pull/16535))

### [Spanner](/google/cloud/spanner/README.md)

- feat(spanner): add support for Queues in mutations ([#16549](https://github.com/googleapis/google-cloud-cpp/pull/16549))

### [Storage](/google/cloud/storage/README.md)

- feat(storage): export gRPC channel creation latency metric by transport type ([#16538](https://github.com/googleapis/google-cloud-cpp/pull/16538))
- fix(storage): hedged read attempts must not own the connection ([#16534](https://github.com/googleapis/google-cloud-cpp/pull/16534))
- fix(storage): mark async writer idle before invoking flush callbacks ([#16504](https://github.com/googleapis/google-cloud-cpp/pull/16504))
- fix(storage): add App Hub storage.googleapis.com prefix to destination.id ([#16480](https://github.com/googleapis/google-cloud-cpp/pull/16480))
- fix(storage): preserve metadata in ReadAll() for 0-byte objects ([#16499](https://github.com/googleapis/google-cloud-cpp/pull/16499))

### [Google APIs interface definitions](https://github.com/googleapis/googleapis)

- This release is based on definitions as of [2026-09-29T15:45:54-07:00](https://github.com/googleapis/googleapis/tree/28769825ec5fa31815f172b0de490a84e74cb97a)

## v3.11.0 - 2026-10

### Removed Libraries

- The `automl` client library has been removed because the Cloud AutoML service has been turned down.
- The `timeseriesinsights` client library has been removed because the Timeseries Insights service has been turned down.

### [Bigtable](/google/cloud/bigtable/README.md)

- fix(bigtable): fix build when OTel metrics disabled ([#16519](https://github.com/googleapis/google-cloud-cpp/pull/16519))

### [Spanner](/google/cloud/spanner/README.md)

- feat(spanner): add Request ID header support ([#16448](https://github.com/googleapis/google-cloud-cpp/pull/16448))

### [Storage](/google/cloud/storage/README.md)

- feat(storage): add OpenTelemetry counters for read hedging ([#16410](https://github.com/googleapis/google-cloud-cpp/pull/16410))
- feat(storage): add MaxTotalHedgesOption, a lifetime cap on read hedges ([#16503](https://github.com/googleapis/google-cloud-cpp/pull/16503))
- feat(storage): log effective gRPC transport and channel connection readiness ([#16478](https://github.com/googleapis/google-cloud-cpp/pull/16478))
- fix(storage): break HedgingThreadPool ownership cycle in hedge tasks ([#16479](https://github.com/googleapis/google-cloud-cpp/pull/16479))
- feat(storage): log transient errors retried on the async and bidi paths ([#16468](https://github.com/googleapis/google-cloud-cpp/pull/16468))
- feat(storage): log transient errors retried on the sync paths ([#16467](https://github.com/googleapis/google-cloud-cpp/pull/16467))
- feat(storage): extend read hedging to mid-stream chunk reads ([#16446](https://github.com/googleapis/google-cloud-cpp/pull/16446))
- feat(storage): support DirectPath over Interconnect in GCS gRPC ([#16408](https://github.com/googleapis/google-cloud-cpp/pull/16408))

### [Common Libraries](/google/cloud/README.md)

- fix(openssl): openssl v4.x X509_get_subject_name usage ([#16516](https://github.com/googleapis/google-cloud-cpp/pull/16516))

### [Google APIs interface definitions](https://github.com/googleapis/googleapis)

- This release is based on definitions as of [2026-09-29T15:45:54-07:00](https://github.com/googleapis/googleapis/tree/28769825ec5fa31815f172b0de490a84e74cb97a)

## v3.10.0 - 2026-09

### Debian Bullseye EOL

We have stopped supporting Debian 11 (Bullseye) as it has reached [EOL](https://www.debian.org/News/2026/20260831).

### GDCH Service Identity Authentication

- Support for authenticating with [GDCH Service Identity](https://docs.cloud.google.com/distributed-cloud/hosted/docs/latest/gdcag/platform/pa-user/service-identity) credentials for both REST and gRPC endpoints is now available.

### [Storage](/google/cloud/storage/README.md)

- fix(storage): ensure thread-safe stream resumption in ObjectDescriptorImpl ([#16440](https://github.com/googleapis/google-cloud-cpp/pull/16440))
- fix(storage): bypass full object checksum validation on unfinalized objects in ObjectDescriptorImpl ([#16435](https://github.com/googleapis/google-cloud-cpp/pull/16435))
- fix(storage): track persisted byte offset for async writer flush promises ([#16417](https://github.com/googleapis/google-cloud-cpp/pull/16417))
- fix(storage): add unit tests for ReadRange bounded and unbounded completions ([#16419](https://github.com/googleapis/google-cloud-cpp/pull/16419))
- fix(storage): support download stall timeout in async BiDi reads ([#16418](https://github.com/googleapis/google-cloud-cpp/pull/16418))

### [Common Libraries](/google/cloud/README.md)

- fix(rest): merge env vars when setting CURLOPT_NOPROXY ([#16420](https://github.com/googleapis/google-cloud-cpp/pull/16420))

### [Google APIs interface definitions](https://github.com/googleapis/googleapis)

- This release is based on definitions as of [2026-08-25T16:39:57-07:00](https://github.com/googleapis/googleapis/tree/d10ac9249540add035ce07b6a54028ab643e1532)

## v3.9.0 - 2026-09 

### Dependency version update

- Updated minimum version of libcurl from 7.74.0 to 8.7.1. This was done primarily to avoid a known bug introduced in libcurl 8.5.0. For more information, see [Issue #16343](https://github.com/googleapis/google-cloud-cpp/issues/16343).

### New Libraries

We are happy to announce the following GA libraries. Unless specifically noted,
the APIs in these libraries are stable, and are ready for production use.

- [Cloud FTP API](/google/cloud/ftp/README.md)
- [Lakehouse API](/google/cloud/biglake/README.md)
- [Workload Identity API](/google/cloud/workloadidentity/README.md)

### [Bigtable](/google/cloud/bigtable/README.md)

- feat(bigtable): enable directpath probe and cloudpath fallback with diagnostics ([#16388](https://github.com/googleapis/google-cloud-cpp/pull/16388))

### [Storage](/google/cloud/storage/README.md)

- feat(storage): separate read and hedging thread pools ([#16389](https://github.com/googleapis/google-cloud-cpp/pull/16389))
- fix!: require minimum libcurl 8.7.1 to fix curl bug ([#16375](https://github.com/googleapis/google-cloud-cpp/pull/16375))
- fix(storage): guard against overlapping stream requests in AsyncWriterConnectionBuffered ([#16364](https://github.com/googleapis/google-cloud-cpp/pull/16364))
- feat(storage): Add more test coverage for initial read ranges in AsyncClient::Open() ([#16357](https://github.com/googleapis/google-cloud-cpp/pull/16357))
- feat(storage): implement TTFB speculative hedging with configurable connect timeouts ([#16344](https://github.com/googleapis/google-cloud-cpp/pull/16344))
- fix(storage): do not retry permanent errors in async writer resume ([#16340](https://github.com/googleapis/google-cloud-cpp/pull/16340))
- feat(storage): expose initial read ranges in AsyncClient ([#16341](https://github.com/googleapis/google-cloud-cpp/pull/16341))
- fix(storage): do not close object descriptor span on reader completion ([#16321](https://github.com/googleapis/google-cloud-cpp/pull/16321))
- feat(storage): add telemetry for pre-warmed ranges in ObjectDescriptorImpl ([#16323](https://github.com/googleapis/google-cloud-cpp/pull/16323))

### [Google APIs interface definitions](https://github.com/googleapis/googleapis)

- This release is based on definitions as of [2026-08-25T16:39:57-07:00](https://github.com/googleapis/googleapis/tree/d10ac9249540add035ce07b6a54028ab643e1532)

## v3.8.0 - 2026-08

### Removed Libraries

- The `parallelstore` client library has been removed because the Parallelstore service has been deprecated.

### New Libraries

We are happy to announce the following GA libraries. Unless specifically noted,
the APIs in these libraries are stable, and are ready for production use.

- [Agent Identity API](/google/cloud/agentidentity/README.md)

### [Cloud Quotas API](/google/cloud/cloudquotas/README.md)
 - The library has been expanded to include the QuotaAdjusterSettingsManager service.

### [Cloud Sql Admin API](/google/cloud/sql/README.md)
 - The library has been expanded to include the Backups and FeatureEligibility services.

### [Pub/Sub](/google/cloud/pubsub/README.md)

- fix(pubsub): avoid deadlock by ensuring lease refresh timer runs on cq thread ([#16297](https://github.com/googleapis/google-cloud-cpp/pull/16297))

### [Storage](/google/cloud/storage/README.md)

- fix(storage): remove duplicate Query calls from AsyncWriterConnectionBuffered and AsyncWriterConnectionResumed ([#16315](https://github.com/googleapis/google-cloud-cpp/pull/16315))
- feat(storage): formally deprecate MD5HashValue and Crc32cChecksumValue ([#16311](https://github.com/googleapis/google-cloud-cpp/pull/16311))
- fix(storage): limit retries in InsertObjectWithBadChecksum sample ([#16322](https://github.com/googleapis/google-cloud-cpp/pull/16322))
- feat(storage): implement pacing & eviction for pre-warmed ranges in ObjectDescriptorImpl ([#16309](https://github.com/googleapis/google-cloud-cpp/pull/16309))
- fix(storage): redesign AsyncWriterConnectionImpl Flush and Query ([#16307](https://github.com/googleapis/google-cloud-cpp/pull/16307))
- feat(storage): support pre-warming read ranges in AsyncConnection ([#16275](https://github.com/googleapis/google-cloud-cpp/pull/16275))
- fix(storage): Use append_object_spec in EnrichSpan for ResumeAppendableUpload ([#16296](https://github.com/googleapis/google-cloud-cpp/pull/16296))
- feat(storage): Make PrecomputedChecksumsOption compatible with Options ([#16295](https://github.com/googleapis/google-cloud-cpp/pull/16295))
- feat(storage): add resource span attributes for ACO ( App Centric Observability ) for rewrite API in async client ([#16285](https://github.com/googleapis/google-cloud-cpp/pull/16285))
- feat(storage): add resource span attributes for ACO ( App Centric Observability ) for async client ([#16151](https://github.com/googleapis/google-cloud-cpp/pull/16151))
- fix(storage): consume server responses before finishing stream in AsyncWriter Close/Finalize ([#16270](https://github.com/googleapis/google-cloud-cpp/pull/16270))
- feat(storage): migrate sync client to unified checksum options ([#16264](https://github.com/googleapis/google-cloud-cpp/pull/16264))
- fix(storage): preserve flush state across concurrent flushes in async writers ([#16274](https://github.com/googleapis/google-cloud-cpp/pull/16274))
- feat(storage): add support for bucket metadata call in async client ([#16262](https://github.com/googleapis/google-cloud-cpp/pull/16262))
- feat(storage): add resource span attributes for ACO ( App Centric Observability ) ([#16119](https://github.com/googleapis/google-cloud-cpp/pull/16119))
- feat(storage): Migrate async client to unified checksum options ([#16261](https://github.com/googleapis/google-cloud-cpp/pull/16261))
- feat(storage): introduce unified checksum options and deprecate old options ([#16260](https://github.com/googleapis/google-cloud-cpp/pull/16260))
- fix(storage): prevent indefinite hang when calling Close() on async appendable uploads ([#16255](https://github.com/googleapis/google-cloud-cpp/pull/16255))

### [Google APIs interface definitions](https://github.com/googleapis/googleapis)

- This release is based on definitions as of [2026-07-28T18:29:07-07:00](https://github.com/googleapis/googleapis/tree/b8486a2f44f15dc578a9dc1e17b144253079d5c1)

## v3.7.0 - 2026-07

### Removed Libraries

- The `pubsublite` client library has been removed because the Pub/Sub Lite service has been turned down.

### New Libraries

We are happy to announce the following GA libraries. Unless specifically noted,
the APIs in these libraries are stable, and are ready for production use.

- [Agent Registry API](/google/cloud/agentregistry/README.md)

### [Bigtable](/google/cloud/bigtable/README.md)

- Explicit instance declaration is now encouraged during client initialization via a new overload of `MakeDataConnection` that takes a `std::vector<InstanceResource>`. Specifying the target instances at client startup enables optimizing connection pooling (pre-warming/priming channels) and telemetry. The experimental `InstanceChannelAffinityOption` has been removed; the new `MakeDataConnection` overload should be used instead.

  ```cpp
  #include "google/cloud/bigtable/data_connection.h"

  namespace cbt = ::google::cloud::bigtable;

  auto connection = cbt::MakeDataConnection(
      {cbt::InstanceResource(google::cloud::Project("my-project"), "my-instance")},
      google::cloud::Options{});
  ```

- fix(bigtable): safely handle error states in metadata retrieval ([#16225](https://github.com/googleapis/google-cloud-cpp/pull/16225))
- cleanup(bigtable)!: remove experimental InstanceChannelAffinityOption ([#16213](https://github.com/googleapis/google-cloud-cpp/pull/16213))
- feat(bigtable): add explicit instance MakeDataConnection ([#16191](https://github.com/googleapis/google-cloud-cpp/pull/16191))
- feat(bigtable): Add support for adding tags to an Instance in InstanceConfig ([#16014](https://github.com/googleapis/google-cloud-cpp/pull/16014))
- fix(bigtable): DynamicChannelPoolSizingPolicyOption used correctly ([#16188](https://github.com/googleapis/google-cloud-cpp/pull/16188))

### [Storage](/google/cloud/storage/README.md)

- feat(storage): Add full object checksum validation for appendable uploads finalize ([#16245](https://github.com/googleapis/google-cloud-cpp/pull/16245))
- fix(storage): enforce mutual exclusion between Close() and Finalize() in async writers ([#16211](https://github.com/googleapis/google-cloud-cpp/pull/16211))
- fix(storage): add Close() support to AsyncWriterConnectionResumed ([#16163](https://github.com/googleapis/google-cloud-cpp/pull/16163))

### [Google APIs interface definitions](https://github.com/googleapis/googleapis)

- This release is based on definitions as of [2026-06-23T06:02:24-07:00](https://github.com/googleapis/googleapis/tree/b6f9ff05aaec18070232a1ab36da98e684bc7909)

## v3.6.0 - 2026-06

### New Libraries

We are happy to announce the following GA libraries. Unless specifically noted,
the APIs in these libraries are stable, and are ready for production use.

- [Data Analytics API with Gemini](/google/cloud/geminidataanalytics/README.md)

### Updated Libraries

- [Network Security API] has been updated with several additional services ([#16122](https://github.com/googleapis/google-cloud-cpp/pull/16122)) 

### Auth

- [Google Distributed Cloud Hosting (GDCH) Service Account credentials](https://docs.cloud.google.com/distributed-cloud/hosted/docs/latest/gdcag/platform/pa-user/service-identity)
  are now supported for REST endpoints. Support for gRPC endpoints will be
  available in a future release.

### [Storage](/google/cloud/storage/README.md)

- fix(storage): avoid premature flush completion and concurrent writes in AsyncWriterConnectionBuffered ([#16169](https://github.com/googleapis/google-cloud-cpp/pull/16169))
- feat(storage): implement GCS overrun logging and resume prevention ([#16150](https://github.com/googleapis/google-cloud-cpp/pull/16150))
- fix(storage): add Close() support to AsyncWriterConnectionBuffered ([#16145](https://github.com/googleapis/google-cloud-cpp/pull/16145))
- fix(storage): Set the idempotency token for async rewrites ([#16114](https://github.com/googleapis/google-cloud-cpp/pull/16114))
- fix(storage): Add telemetry tracing support for async stream Close() ([#16118](https://github.com/googleapis/google-cloud-cpp/pull/16118))
- feat(storage): Add full object read checksum validation for Open ([#16120](https://github.com/googleapis/google-cloud-cpp/pull/16120))
- fix(storage): use server-reported size and crc on stream reconnect to avoid duplicate writes ([#16115](https://github.com/googleapis/google-cloud-cpp/pull/16115))
- fix(storage): Implement clean half-close stream teardown for appendable uploads ([#16112](https://github.com/googleapis/google-cloud-cpp/pull/16112))
- feat(storage): Add full object checksum validation for appendable uploads ([#16110](https://github.com/googleapis/google-cloud-cpp/pull/16110))
- feat(storage): Add read chunkwise checksum validation for sync grpc read ([#16107](https://github.com/googleapis/google-cloud-cpp/pull/16107))
- fix(storage): Resolve potential race condition in AsyncWriterConnectionImpl ([#16099](https://github.com/googleapis/google-cloud-cpp/pull/16099))
- feat(storage): Add delete object source field in ComposeObject API ([#16094](https://github.com/googleapis/google-cloud-cpp/pull/16094))
- feat(storage): Extend idempotency token use to all async mutation operations ([#16100](https://github.com/googleapis/google-cloud-cpp/pull/16100))

### [Common Libraries](/google/cloud/README.md)

- fix: remove deprecated ATOMIC_VAR_INIT usage ([#16127](https://github.com/googleapis/google-cloud-cpp/pull/16127))
- fix(testing_util): link opentelemetry-cpp SDK as PUBLIC ([#16101](https://github.com/googleapis/google-cloud-cpp/pull/16101))

### [Google APIs interface definitions](https://github.com/googleapis/googleapis)

- This release is based on definitions as of [2026-05-25T07:03:03-07:00](https://github.com/googleapis/googleapis/tree/ef19b7b7a73f19f33ab86c5b3603e9590025acd7)

## v3.5.0 - 2026-05

### [Bigtable](/google/cloud/bigtable/README.md)

- fix(bigtable): treat NOT_FOUND and PERMISSION_DENIED on channel refresh as success ([#16086](https://github.com/googleapis/google-cloud-cpp/pull/16086))
- feat(bigtable): add DeadlineOption ([#16085](https://github.com/googleapis/google-cloud-cpp/pull/16085))

### [Storage](/google/cloud/storage/README.md)

- fix(storage): Reset write offset on gRPC BidiWriteObject resumable uploads ([#16083](https://github.com/googleapis/google-cloud-cpp/pull/16083))
- fix(storage): Handle request transformation after gRPC BidiWriteObject redirects ([#16073](https://github.com/googleapis/google-cloud-cpp/pull/16073))

### [Google APIs interface definitions](https://github.com/googleapis/googleapis)

- This release is based on definitions as of [2026-04-22T13:12:27-07:00](https://github.com/googleapis/googleapis/tree/20ac242a6b3a723cb10c1a0201209261addaf7d8)

## v3.4.0 - 2026-04

### [Bigtable](/google/cloud/bigtable/README.md)

- Dynamic Channel Pool support has been added as an opt-in feature. It can be
  enabled via the [InstanceChannelAffinityOption](https://github.com/googleapis/google-cloud-cpp/blob/f3de489be4caaaf17e589c7fd7e427488c474f61/google/cloud/bigtable/options.h#L186)
  and configured via the [DynamicChannelPoolSizingPolicyOption](https://github.com/googleapis/google-cloud-cpp/blob/f3de489be4caaaf17e589c7fd7e427488c474f61/google/cloud/bigtable/options.h#L222).

### [Data Catalog](/google/cloud/datacatalog/README.md)

- Added Data Lineage Config Management library.([#16069](https://github.com/googleapis/google-cloud-cpp/pull/16069))

### [Dataplex](/google/cloud/dataplex/README.md)

- Added Business Glossary library.([#16072](https://github.com/googleapis/google-cloud-cpp/pull/16072))
- Added CMEK library.([#16072](https://github.com/googleapis/google-cloud-cpp/pull/16072))
- Added Data Products library.([#16072](https://github.com/googleapis/google-cloud-cpp/pull/16072))

### [Spanner](/google/cloud/spanner/README.md)

- feat(spanner): set read lock mode at client level ([#16068](https://github.com/googleapis/google-cloud-cpp/pull/16068))

### [Storage](/google/cloud/storage/README.md)

- feat(storage): add IsOpen API for zonal read operation ([#16063](https://github.com/googleapis/google-cloud-cpp/pull/16063))

### [Google APIs interface definitions](https://github.com/googleapis/googleapis)

- This release is based on definitions as of [2026-04-02T09:44:56-07:00](https://github.com/googleapis/googleapis/tree/c8ca5bce5cbabac76b8619bd8d63ac10bb0561a9)

## v3.3.0 - 2026-03

### New Libraries

We are happy to announce the following GA libraries. Unless specifically noted,
the APIs in these libraries are stable, and are ready for production use.

- [Gemini Enterprise for Customer Experience API](/google/cloud/ces/README.md)
- [Cluster Director API](/google/cloud/hypercomputecluster/README.md)
- [Vector Search API](/google/cloud/vectorsearch/README.md)
- [Vision AI API](/google/cloud/visionai/README.md)
- [Workload Manager](/google/cloud/workloadmanager/README.md)

### [Storage](/google/cloud/storage/README.md)

- feat(storage): Get/Insert/Update/Patch Object contexts ([#15933](https://github.com/googleapis/google-cloud-cpp/pull/15933))

### [Google APIs interface definitions](https://github.com/googleapis/googleapis)

- This release is based on definitions as of [2026-02-23T01:04:53-08:00](https://github.com/googleapis/googleapis/tree/edfe7983b9d99d6244b4d7636d25fa6e752a2041)

## v3.2.0 - 2026-02

### [Cloud Key Management Service](/google/cloud/kms/README.md)

- feat: Added DeleteCryptoKey and DeleteCryptoKeyVersion RPCs to permanently remove resources.
- feat: Introduced the RetiredResource resource to track records of deleted keys and prevent the reuse of their resource names.
- feat: Added ListRetiredResources and GetRetiredResource RPCs to manage and view these records.

## v3.1.0 - 2026-02

### Default Retry Policy Changes

All libraries except Bigtable, PubSub, Spanner, and Storage have had their
default maximum retry policy duration reduced from 30 minutes to 10 minutes.

## v3.0.0 - 2026-02

**BREAKING CHANGES**

As previously announced, `google-cloud-cpp` now requires C++ >= 17. This is
motivated by similar changes in our dependencies, and because C++ 17 has been
the default C++ version in all the compilers we support for several years.

We think this change is large enough that deserves a major version bump to
signal the new requirements. Additionally, we have decommissioned previously
deprecated API features and have also made some previously optional dependencies
required.

**NOTE**: Please refer to the [V3 Migration Guide](/doc/v3-migration-guide.md) 
for details on updating existing applications using v1.x.y or v2.x.y.
