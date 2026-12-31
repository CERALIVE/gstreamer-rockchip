## Cherry-pick source registry

> **Warning: history only.** The two 1.15.0 merges changed no files. A later
> normal `git merge` treats these commits as already merged and will not
> bring back skipped changes. This registry is the only list of what we skipped.

### Earlier audit

The original JeffyCN/mirrors `gstreamer-rockchip` audit remains frozen at
`a0d45af504099b4b82f3d3377019a63d357e7cef`. Its five decisions about commits
in the new comparison appear once, in the JeffyCN table below. The remaining
earlier sources are:

| Source | Resolution in this fork |
|---|---|
| irlserver `755aeb9` | Fork base; includes BELABOX and irlserver-datagutt features. |
| kelvinlawson `d27ae92` | Clean `-x` port: unmatched-PTS pending-frame bound. |
| JeffyCN `7ffd7f4` | Already an ancestor; regression lock only. |
| kelvinlawson `892f662` | Selective DMA_DRM negotiation port; linear output only, GStreamer 1.22 preserved. |
| kelvinlawson `b93ecb6` / BoxCloudIRL `3b58acf` | DMA32 and used-path RGA behavior already inherited; regression lock only. |
| kelvinlawson `44578bd` | Adapted into codec-aware no-output decoder accounting; broad size/PTS heuristics were rejected in review. |
| JeffyCN `31ee8bd` | `SKIP-ALREADY-PRESENT`; stride semantics remain board-gated. |
| radxa-pkg `3ccc1e3` | Rejected: packaging wrapper for already-present `31ee8bd`, no source delta. |
| 03vmate `ecb4bc17447c1a6694ee16ee74eae36fbf546642` | Adapted the 64-bit DRM modifier mask for `rkximagesink` and checked the index before shifting. |
| vibenomics (Thane Morgan) `6bf987211b8b189b987441f4da4f4db996ea1145` | Adapted the decoder drop reasons and counters, not the display changes. |
| deviceio (Thomas Weustenfeld) `a6fd41a1f8c7137126c1858ca0147f3c1a01c451` | Adapted the H.265 level checks for padded size, width and height. |

See the [fix audit](../fix-audit.md) for earlier tests and review evidence.

### 1.15.0 history review

Start at CERALIVE `5e4254544f13`. Count JeffyCN through `a3c95b615106` first,
then irlserver through `5a43ca49762e`. Of the 69 new commits reachable from
irlserver, 27 also come through JeffyCN. That leaves 64 + 42 distinct commits.
Owner names the source history, not necessarily the Git author. Short IDs in
the reasons below refer to earlier CERALIVE work unless otherwise noted.

- **TAKE** selects only the stated idea for a separate, tested port. It does
  not mean the fix has landed.
- **LATER** needs the evidence or consumer named in the row.
- **NO** means no new port, including when this fork already has the change.

#### JeffyCN

| SHA | Owner | Purpose | Verdict | Reason |
|---|---|---|---|---|
| `57efb43bbe80` | JeffyCN | Default JPEG to fixed quality and change quality types | LATER | Check signed property access separately without changing the CBR default. |
| `a910efebc5f4` | JeffyCN | Retry JPEG input poll timeouts | NO | Already ported and corrected for pinned MPP so permanent errors still surface. |
| `ec14edcfc8b8` | JeffyCN | Share packet submission and output polling across decoders | NO | Replacing JPEG tasks changes packet ownership and can block cancellation. |
| `da286a46a8d2` | JeffyCN | Offer JPEG encoder DMA-BUF input | LATER | Prove each layout with a still-image consumer before advertising it. |
| `1ceaf42ca318` | JeffyCN | Correct decoder DMA-BUF caps | NO | Already a clean `-x` port. Keep newer linear DMA_DRM negotiation too. |
| `666203a8a847` | JeffyCN | Query MPP for JPEG buffer size | NO | Unchecked query results can fall below the required output size. |
| `1c4afb339478` | JeffyCN | Stretch X output when aspect preservation is off | NO | Uses the wrong variable. Use the corrected result below. |
| `dcbcd6454ef8` | JeffyCN | Free copied video packets after submission | NO | Checking ownership after transfer can read a recycled JPEG packet. |
| `8e54070a83a2e2ee8a940fc334c109096f70d586` | JeffyCN (Jeffy Chen) | Correct the X sink aspect check | TAKE | Use the corrected pair of lines so disabling aspect preservation fills the rectangle. |
| `973fd0e6815d` | JeffyCN | Free parent memory before clearing buffer groups | NO | Picked then reverted. Review disproved the assumed release order. |
| `5f45bd4c3868` | JeffyCN | Capture packet ownership before send and clear cached frames | NO | Already adapted for our decoder callbacks and reset path. |
| `c5601186c8c0` | JeffyCN | Poll leftover encoder packets after reset | NO | Our earlier adaptation also waits through temporary gaps. |
| `1e3ae40ac2bd` | JeffyCN | Reset JPEG without sending end of stream on cancellation | NO | Our reset already runs before locking. This does not reclaim queued output. |
| `a0d45af504099b4b82f3d3377019a63d357e7cef` | JeffyCN (Jeffy Chen) | Collect leftover JPEG output before reset | TAKE | Reclaim attached packets once on interrupted stops through our task queue, not a second frame reader. |
| `a09d56bbbb5c` | JeffyCN | Extract RGA conversion and share format lookup | NO | The lookup hides later formats and direct blits bypass our driver and health checks. |
| `b673bdc42de8` | JeffyCN | Add GPU conversion | NO | Readback copies pixels and a failed render can report success. |
| `890834cccdda` | JeffyCN | Retry decoder conversions on the GPU | NO | Keep explicit RGA failures rather than retrying through a second backend. |
| `df7135470202f6096cef28c95a437a84663910bc` | JeffyCN (Fabien Danieau) | Advertise H.264 constrained baseline | TAKE | Strict peers need the profile in both the template and actual caps when the header supports it. |
| `bd16b2b5c756` | JeffyCN | Derive H.264 level from input blocks and rate | NO | Ignores bitrate and output scaling. Use the single rate table approach below. |
| `048e72f4f866` | JeffyCN | Offer DMA-BUF across video encoder formats | LATER | H.26x already accepts NV12. Verify other layouts individually. |
| `4b68d0fba9ec` | JeffyCN | Request one more buffer than the pending limit | NO | Avoid a 17-picture minimum at default depth without a camera memory budget. |
| `dfcb38f32669` | JeffyCN | Select a Mali render node | NO | We have no GPU backend to initialize. |
| `ebc758a13d42` | JeffyCN | Scan past unknown format placeholders | NO | Our lookup already uses the array length. |
| `f0c3eea06dfe` | JeffyCN | Use full-height 4:2:2 chroma in GPU reads | NO | Our converter already models full-height NV16 and NV61 chroma. |
| `a355fa15bc94` | JeffyCN | Index shader pixels from texture coordinates | NO | No corresponding shader in our RGA path. |
| `3550f12a9565` | JeffyCN | Sample each chroma pair from its even byte | NO | Our hardware conversion does not use the RGB shader. |
| `bff0659a51c1` | JeffyCN | Render RGB targets through 2D textures | NO | Only applies to the excluded GPU renderer. |
| `013cbd93dc04` | JeffyCN | Reformat KMS source and encoder templates | NO | Formatting only, with no caps change. |
| `e16836c208c8` | JeffyCN | Add DMA heap upload and download elements | LATER | Consider a lab fixture for RAM sources, not production copies or new factories. |
| `8cb8e373b0d0` | JeffyCN | Offer AFBC output with a fixed DRM modifier | LATER | Require a verified importer and exact layout rather than guessing from plain caps. |
| `32601ee669f6` | JeffyCN | Replace private compressed caps with DMA_DRM | NO | Breaks private peers and GStreamer 1.22. Fix state release on refusal separately. |
| `a0a66c92801d` | JeffyCN | Handle packed 10-bit stride and retry failed format setup | LATER | Verify packed input separately and test retries through final negotiation, not just stride setup. |
| `f30bd7b47ff4` | JeffyCN | Route 8-bit 4:2:2 input by codec | LATER | Verify native imports and chroma order before changing conversion rules. |
| `ba4890ea871f` | JeffyCN | Strip IVF headers from VP8 encoder output | NO | RK3588 is not expected to register this encoder. |
| `e16667c4a520d36aa42d43b82f794dca95590acf` | JeffyCN (Jeffy Chen) | Bound decoder packet retries | TAKE | Limit refused input to two seconds of polling, cancel on flush and exclude blocked downstream pushes. |
| `70471c9fbc86` | JeffyCN | Mark JPEG output parsed and identify SOF 0 | LATER | Verify one complete baseline image per buffer before changing caps. |
| `80268cb60739` | JeffyCN | Accept DMA_DRM in the X sink | LATER | Check actual plane support and failed imports without a fallback pool first. |
| `c44de6e64016` | JeffyCN | Add a shared blitter and `rgavideoconvert` | NO | A new factory, normal pixel copies and newer DRM APIs conflict with our converter contract. |
| `d58667cd0dd3` | JeffyCN | Renegotiate KMS source DMA formats | LATER | Resolve caps ownership, modifier checks and 1.22 compatibility before screen capture. |
| `63deeab5c11e` | JeffyCN | Repeat a static framebuffer | LATER | Distinguish a still screen from a disconnected display and make waits interruptible. |
| `e677ac369aa7` | JeffyCN | Frame unparsed JPEG input internally | LATER | Prefer `jpegparse` until resynchronization is bounded and incomplete tails are rejected. |
| `09074abc09a5` | JeffyCN | Refuse conversion after failed AFBC input import | LATER | Also check rotation, scaling and split memory before enabling compressed encoder input paths. |
| `e2dd36bde817` | JeffyCN | Correct encoder transfer and mapping failures | NO | Already covered locally. This intermediate change passes a null destination to RGA. |
| `c8561b9f6daf` | JeffyCN | Check downstream endpoints before offering DMA | NO | Accepting plain caps does not prove DMA feature support. |
| `2e8cf45a53fad97aa62ad4b8d0bf0f172a00eaf9` | JeffyCN (Jeffy Chen) | Avoid compressed decode when conversion is needed | TAKE | Request no AFBC for transforms, including crop, to avoid a predictable negotiation failure. |
| `94cb97af1a42` | JeffyCN | Route compressed frames through GPU or RGA | NO | No qualified GPU path, and passing crop metadata is not the same as applying crop. |
| `8adf512178f4` | JeffyCN | Remove the forced RFBC label | LATER | Check override users and detection on older MPP headers first. |
| `c32dd6a7b4ee` | JeffyCN | Remove KMS and decoder DMA feature switches | NO | Existing pipelines rely on explicit controls. |
| `219927e6f146` | JeffyCN | Derive AFBC layout from MPP | LATER | The pinned headers lack the getter. Verify each modifier with its importer. |
| `6f384845d3d0` | JeffyCN | Discover active DRM planes and modifiers | LATER | A capture trial needs explicit plane selection, export checks and balanced handle cleanup. |
| `d33af1daedf3` | JeffyCN | Pass the negotiated AFBC modifier to display | LATER | Prove exact plane support and invalidate cached imports on layout changes. |
| `4915495e4b9e` | JeffyCN | Remove an extra passthrough reference | LATER | Apply only to a future identity path, not independently owned asynchronous buffers. |
| `b52d2c19b77f` | JeffyCN | Borrow RGA destination memory after transfer | NO | Our encoder already borrows it from the owning buffer. |
| `405324b01bc4` | JeffyCN | Look up a shared DMA heap allocator type | NO | Duplicate definitions can still race during registration. |
| `9e34890b305a` | JeffyCN | Initialize logging before opening a heap | NO | Local heap diagnostics already initialize before use. |
| `4ab45eb823b7` | JeffyCN | Discover non-system DMA heaps | NO | Skips our preferred system heaps. |
| `df6722bde32c` | JeffyCN | Remove unused converter format helpers | NO | No corresponding helpers in our converter. |
| `4a4b0ba8232e` | JeffyCN | Probe RGA read and write formats separately | LATER | Consider diagnostics only. Independent probes cannot prove a conversion pair works. |
| `1b167cef4f09` | JeffyCN | Map UYVY in the shared table | NO | Our converter already maps UYVY. |
| `b8bcc955a8b7` | JeffyCN | Forward unchanged DMA frames | LATER | Verify layout, color, pool compatibility and buffer lifetime before bypassing conversion. |
| `c7a1c65b6443` | JeffyCN | Reuse padded input from the same heap | LATER | Test layout and size checks with actual producer pools before reusing storage. |
| `f8fe4e36d997` | JeffyCN | Prefer the input format during negotiation | NO | Our converter already prefers it within the chosen caps structure. |
| `f116bf3dffdbd972dfffa298cf3c15d467796b92` | JeffyCN (Josef Kolář) | Align mapped RGA reads | TAKE | Warn once about misalignment. Keep streaming without adding a CPU copy. |
| `a3c95b615106` | JeffyCN | Guard packed NV16 decoder and X mappings | NO | We already probe the enum and do not use those DRM cases. |

#### irlserver

These include earlier CeraLive fixes carried back through irlserver under
different commit IDs. A matching local fix does not imply identical files.

| SHA | Owner | Purpose | Verdict | Reason |
|---|---|---|---|---|
| `c32a52406f8e` | irlserver | Add output rate and frame drop controls | NO | Already inherited in `fa13a02`. |
| `ea699f8069a3` | irlserver | Add refresh, frame size and scene tuning controls | NO | Already inherited in `54f5465`. |
| `77feb8a1bc11` | irlserver | Expose HEVC profile, tier, level and SAO | NO | Already inherited in `fe97c85`. |
| `70cf4daca18f` | irlserver | Allow live width and height changes | NO | Already inherited in `a847e90`. |
| `9c03d2b193f1` | irlserver | Configure temporal layers | NO | Already in our fork base `755aeb9`. |
| `a60ef4a20138` | irlserver | Remove crop metadata through its embedded GstMeta | NO | `b1c6844` already passes the correct pointer. |
| `a86e35a98b3d` | irlserver | Resolve JeffyCN integration by passing crop to RGA and retaining metadata on GPU fallback | NO | We apply crop on RGA success without a GPU retry or the merged pending-plus-one pool minimum. |
| `da448280b0bc` | irlserver | Limit pending frames on timestamp mismatch | NO | `c88107b` already ports Kelvin Lawson's fix. Keep held pictures out of matching. |
| `90c71d436bb1` | irlserver | Offer linear DMA_DRM to ready peers | NO | `05f191c` already adapts the kelvinlawson negotiation change. |
| `775ae7b5a699` | irlserver | Preserve compressed caps outside linear negotiation | NO | `391e357` already separates compressed output. |
| `ab88fcbe0c53` | irlserver | Synchronize encoder property snapshots | NO | `86229f6` already protects live property access. |
| `8a32f8b82566` | irlserver | Check setting writes and correct the drop threshold key | NO | `0f81dfa` already checks writes and uses `rc:drop_thd`. |
| `ae033abe605f` | irlserver | Apply zero-valued tuning resets | NO | `844453d` already writes cleared settings. |
| `850372a6474d` | irlserver | Recompute automatic bitrate and GOP | NO | `16b61e3` already uses effective output geometry and rate. |
| `5eb6dba056d0` | irlserver | Disable unset super-frame thresholds | NO | `8fbc2d0` already uses the maximum unsigned threshold. |
| `258a699e3dac` | irlserver | Saturate derived bitrate bounds | NO | `9b328c7` already clamps overflow in derived rates. |
| `0cd8cdf6ca18` | irlserver | Discard empty rate-control packets | NO | `0af5b4e` already handles zero-length output. |
| `78bc59f77c37` | irlserver | Mark sync points from intra metadata | NO | `c49f69d` already checks `KEY_OUTPUT_INTRA`. |
| `4f21862ca400` | irlserver | Avoid a second release of appended memory | NO | `9d074c3` already transfers ownership to the buffer. |
| `64f7076e7f21` | irlserver | Fail conversion if frame mapping fails | NO | `3db03d2` already checks both maps. |
| `c973f318da04` | irlserver | Wake producers on flush cancellation | NO | `aa7c308` already checks cancellation. Real pad flush timing needs separate work. |
| `5e51239656b6` | irlserver | Handle a missing oldest encoder frame | NO | `a77ff7a` already guards packet polling. |
| `cbb728cee46f` | irlserver | Count pending frames atomically and report incomplete drain | NO | `1860369` already checks pending and unsent frames. |
| `4b36d97753be` | irlserver | Drain queued pictures before resizing | NO | `0e94d99` already handles geometry changes. Stride changes are separate. |
| `1907aa9a6979` | irlserver | Propagate temporal reference configuration errors | NO | `eb9e3dc` already rejects failed configuration. |
| `d5ae28c44e85` | irlserver | Check codec levels against output rate limits | NO | `9300c24` already checks both H.264 and H.265. |
| `1f153f5618f9` | irlserver | Publish HEVC profile and level | NO | `a01fce7` already includes them in output caps. |
| `bc84a827f70c` | irlserver | Compare level limits using fractional rates | NO | `3f18245` already keeps the exact fraction. |
| `99bffb28a615` | irlserver | Refuse streams beyond all codec levels | NO | `e5efde9` already rejects impossible requests. |
| `b3adf4c3240b` | irlserver | Clean up failed cross-group imports | NO | `380bc5c` already handles allocator failure paths. |
| `4880a81e2fc9` | irlserver | Retire small untimestamped inputs | NO | `7d12668` tried this heuristic. Keep the later codec-aware check to protect small pictures. |
| `5b27faea29df` | irlserver | Recognize parameter-set-only access units | NO | `3536028` already distinguishes headers from coded pictures. |
| `4de5ed5a40c3` | irlserver | Bound drain submission and classify decoder errors | NO | `18bce5f` already limits submission. Waiting after acceptance is separate. |
| `4c916382d4d4` | irlserver | Preserve shutdown failure across output races | NO | `adfa0a7` already tracks the shutdown result separately. |
| `95e53c6cdcfe` | irlserver | Finish the retained picture at drain | NO | `133cd9f` already finishes it. A new picture carrying end of stream is a separate case. |
| `dd6003df5e89` | irlserver | Free copied frame list nodes on reset | NO | `458a4a4` already releases the list. |
| `d87326cc8b2c` | irlserver | Gate packed 10-bit decoder caps on build support | NO | `b336ba3` already guards the format names. |
| `7b5622cca13513630ae027a31a6d7491d3c0c385` | irlserver (Thomas Lekanger) | Select the lowest fitting H.264 level from one table | TAKE | Make `auto` opt-in for smaller streams. Keep the level 4 default and only raise levels during live rate changes. |
| `02f88294bb912fea467938b3fa981691d5e94ad2` | irlserver (Thomas Lekanger) | Rename the anti-flicker setting | TAKE | Support both MPP generations. Try `tune:anti_flicker_str` first per encoder, then `tune:atf_str` only on refusal. |

#### irlserver merges without a separate code change

Each tree matches its second parent exactly. The rows above cover its code.

| SHA | Owner | Purpose | Verdict | Reason |
|---|---|---|---|---|
| `4fa45f5ea159` | irlserver | Merge streaming controls | NO | Same tree as irlserver `77feb8a1`. |
| `6112e902b18e` | irlserver | Merge the crop pointer correction | NO | Same tree as irlserver `a60ef4a2`. |
| `5a43ca49762e` | irlserver | Merge the JeffyCN integration and codec fixes | NO | Same tree as irlserver `02f88294`. |

