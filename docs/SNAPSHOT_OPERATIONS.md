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

## Limits

- The certificate says the content was complete when it was saved. It is not a checksum of the files. Loading a snapshot can add small database files to its folder, and this is normal.
- If the whole `snapshots/` folder is lost in a crash, the node has no snapshot and must recover without one.
- Tests cover a failing disk sync and a process that stops at each step. A real power loss was not tested.
