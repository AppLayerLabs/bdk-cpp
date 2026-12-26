# Snapshots: operator note

A snapshot is a copy of the node's state at one block. The node uses the newest valid one when it starts. Snapshots are in `<node folder>/snapshots/`.

## What you see in the folder

Example for block 5000:

| Name | Meaning |
|---|---|
| `5000/` | The snapshot of block 5000. |
| `5000/.publication-certified-v1` | Written last. It says the snapshot is complete. |
| `.publication-attempt-v1-5000` | Written before `5000/` appears. It says a new version of the program made this snapshot, so the certificate above is required. |
| `.5000.staging.<text>` | An unfinished copy. The node never loads it. |
| `5000.incomplete.<text>` | A failed or damaged copy, kept so that you can inspect it. The node never loads it. |
| `*.staging.<text>` files | Small unfinished marker or certificate files. The node never reads them. |

A snapshot made before certificates existed has no `.publication-attempt-v1-` file. The node still trusts it.

## Rules

1. **Never delete `.publication-attempt-v1-5000` while `5000/` exists.** Without that file, an unfinished snapshot looks like an old trusted one, and the node can load bad data.
2. **Copy a snapshot together with its attempt file.** This also applies to backups. For block 5000, copy both `5000/` and `.publication-attempt-v1-5000`. Hidden files are easy to miss: use `ls -A` to see them.
3. **Stop the node before you copy, restore or clean.**
4. **Do not rename a snapshot folder.** The number must be the block number. The node refuses a snapshot whose number does not match its content.
5. **Use one node process for each folder.**

## If saving a snapshot fails

The node stops. The previous snapshot stays usable.

1. Read the error in `bdk.log`.
2. Fix the cause. A full disk is the most common one.
3. Start the node again. It loads the previous snapshot and continues.

## Cleaning up

Failed attempts are not deleted automatically, and each one can be as large as a full snapshot.

1. Stop the node.
2. Check that a good snapshot exists: a numbered folder with `.publication-certified-v1` inside.
3. Delete `.5000.staging.*` and `5000.incomplete.*`.
4. If you delete an old snapshot, delete the folder `5000/` first and `.publication-attempt-v1-5000` second. Never the other way round.

The small attempt files can stay. They use almost no space.

## "Genesis snapshot ... is an uncertified upgraded publication"

The node refuses `snapshots/0` because its certificate is missing or wrong. Replacing only the folder `0/` is not enough, because `.publication-attempt-v1-0` still asks for a certificate.

1. Stop the node.
2. Get a good copy of the genesis snapshot.
3. Move away `snapshots/0/` first, then `snapshots/.publication-attempt-v1-0`.
4. Put the good copy in place. If it has its own attempt file, copy that file too.
5. Start the node.

## "Refusing to start: cannot load the old chain snapshot"

`<node folder>/old_chain_snapshot/` holds the accounts of the old chain. The node reads it at a start from block 0. If the folder is there but damaged, incomplete or empty, the node does not start: without the old balances it would build a different chain than the other nodes.

1. Stop the node.
2. Copy the complete folder again from a good source. The program that wrote the source must have been stopped cleanly, because a folder that was cut while it was written is refused again.
3. Start the node.

Remove the folder only if this chain must start without the old balances. Without the folder the node starts as usual.

The node cannot see every incomplete copy. When it loads the folder it writes the number of accounts to the log ("Successfully loaded old chain snapshot with ... accounts"). Compare this number on all nodes. The chain makes its first block as soon as enough validators are online, so start the other nodes first, compare their numbers, and start the validators last. On the validators, check the number directly after the start.

## Do not delete CometBFT blocks by hand

CometBFT keeps its own copy of the blocks in `<node folder>/comet/data/`. The node needs them to recover:

1. It loads the newest valid snapshot that is older than the last CometBFT block. Example: block 5000.
2. It asks CometBFT for block 5000. **If that block is missing, the node does not start.**
3. CometBFT sends blocks 5001 and later again, up to its last block. **If one is missing, the node cannot continue.**

So never delete or prune files in `comet/data/` to save space, and never restore a `comet/data/` copy that starts after your newest snapshot. If blocks are already gone, use a newer snapshot from another node, together with its attempt file, or synchronise the node from the start.

## Limits

- The certificate says the content was complete when it was saved. It is not a checksum of the files. Loading a snapshot can add small database files to its folder, and this is normal.
- If the whole `snapshots/` folder is lost in a crash, the node has no snapshot and must recover without one.
- Tests cover a failing disk sync and a process that stops at each step. A real power loss was not tested.
