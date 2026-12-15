# MafiaHub/Framework dependency pin.
#
# KCDC links a prebuilt Framework SDK (cmake/FrameworkBootstrap.cmake), so "which Framework" is part of
# the product, not an environment detail. This file is that record: the release whose archives are
# downloaded at configure time, and the SHA-256 of each archive KCDC consumes. A tag is a mutable ref,
# so the version alone would pin nothing; the hashes are what fix the content, and
# file(DOWNLOAD EXPECTED_HASH) fails the configure if an archive is ever repointed or tampered with.
#
# Plain set(), not CACHE entries: a cached value survives in an existing build tree, so bumping the
# pin here and reconfiguring incrementally would silently keep the old release.
#
# Raising this pin is a release-affecting change: rebuild and re-test the client and the server
# together before tagging. If the new Framework crosses a MAJOR boundary its network build token
# changes (NetworkPeer::BuildToken compares major components), so every peer must update together.
#
# The release notes of every Framework release carry this block ready to paste; or:
# shasum -a 256 Framework-<ver>-*. -DFW_SDK_ROOT or -DFW_SOURCE_DIR (see builds/build.bat) override it.
#
# Before the SDK the pin was the Framework commit in FRAMEWORK_PIN and KCDC built nested in the
# Framework tree; the last commit pin was the one that took the Node 26.12.1 libnode (Framework 37).

# Framework 40.0.0: 38 moved the RPC identifier salt to runtime (InstanceOptions::rpcIdentifierSalt),
# 39 fixed the SDK package config on Linux, 40 ships the scripting-api tooling in the SDK; 40.1 moves voice
# relaying and the client codec off the main thread and lets a client decline a delegated entity; 40.2 serves
# client assets over HTTP on the game port and stops attaching the RakNet statistics plugin; 40.3 reports the
# voice input level only while transmitting and recreates Epic's missing Manifests folder in the launcher.
#
# Framework 41.0.0: the asset download queues on a busy server instead of failing, resumes a cut transfer
# with a fresh retry budget, assembles files from content-addressed chunks, owns the stall watch and the
# failure reason, and can defer lanes past the join and admit downloads beside the player slots. MAJOR:
# AssetPakInfo gained a serialized field, so client and server move together.
# 41.1 runs ready script work between ticks, monitors script time/heap/GC per resource, shows text labels
# per player and recomputes replication interest incrementally and in parallel; 41.2 runs a scripting
# runtime only when its loop has work; 41.3 never makes a log call wait for the outputs; 41.4 keeps the
# game thread off the D3D12 swapchain, carries audit hardening and crash fixes and compiles as C++23.
#
# Framework 42.0.0: the server spreads work over the host's cores. MAJOR, server C++ API: entities are
# reached only through locked handles from Replication::World, packets are handled on their own thread and
# scripts on theirs (docs/server_threading.md). 42.1 adds World::Is, IdsOf and EmplaceState.
# Framework 43.0.0: text labels can follow a bone (attachBone is on the wire, MAJOR); a stream target is
# let past the virtual-world gate everywhere.
# Framework 44.0.0: the client signs its connection request with an Ed25519 account key and the server
# verifies it; accountId is the proven identity (MAJOR, wire). 44.1 keeps the client-reported ids where
# scripts read them, now documented as claims; 44.1.2 carries script events past 64 KiB and reads the
# pending-connection pool from server.json; 44.1.6 adds Hermite interpolation to SnapshotBuffer; 44.3
# lets a game theme the chat box; 44.4 composites the DX12 overlay into HDR10 swapchains; 44.5 keeps
# GPU web views drawing when the GPU path fails; 44.5.1 lets the Linux server exit with stdin open.
set(FRAMEWORK_PIN_VERSION "44.5.1")

# One archive per OS; the Windows one carries the x86 and x64 libraries (KCDC uses x64 only).
set(FRAMEWORK_PIN_SHA256_windows "075c388088cfcc145f635c20dff8558bfbc28712fbbd408ee2f3eb9417acf377")
set(FRAMEWORK_PIN_SHA256_linux "65bd03af86621a8a743dee6f13b0baa7e96b015bca1be4fa5b5eac391dfed006")
