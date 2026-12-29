# Regression tests for the guest's NFS client

`nfs-regress.py` tests the patches in `kexts/free/nfs/` on a running guest. It runs on the host, as a user with sudo:

    tests/nfs/nfs-regress.py                  # all cases, about 3 minutes
    tests/nfs/nfs-regress.py create storm     # only these
    tests/nfs/nfs-regress.py --list           # what the cases check
    tests/nfs/nfs-regress.py --clean          # after a run that was killed

It exports a directory of its own (`/var/tmp/nfs-regress`) and mounts it twice in the guest, once directly and once
through a proxy that can cut connections and fake errors. Each mount is a client of its own to the server, so a recovery
in a test doesn't touch the mounts in use. The guest needs a C compiler. With a kernel that has one of the deadlocks a
test mount hangs; `--clean` then unmounts it by force, and `--stacks FILE` saves the kernel stacks first.

A host whose nfsd frees the file of a revoked lock can lock up when an export is taken away from a client that is gone
(seen with Linux 7.3.8). The clean-up expires the tests' clients before it unexports, and leaves the export alone if it
can't. Don't run `exportfs -u` for it by hand after a hang.

## Patches and cases

"Failed before" means that the case, or the earlier script it was made from, was seen to fail on a kernel without the
patch. For the others the case only puts load on the same code, and passing it doesn't prove the fix.

| Patch | Problem | Case | Failed before |
|---|---|---|---|
| 0001 | deadlock: inactive waits for a busy open file with `n_openlock` held | `storm` | no |
| 0002 | a refused first connection leaves a null function table: panic | `connect` | not by this case; a refused mount at boot did |
| 0003 | deadlock: a file is invalidated with its directory busy | `storm` | no |
| 0004 | reclaim frees a node that the delegation thread uses: panic | `churn` | no |
| 0005 | deadlock: a vnode is dropped with its directory busy | `storm` | no |
| 0006 | a READ that loses to a CLOSE or DELEGRETURN recovers the whole mount | `race`, `modules` | yes (`race`) |
| 0007 | recovery gives up state that the server still has | `keep` | yes |
| 0008 | a file whose state was lost can't be opened again | `lost` | yes |
| 0009 | wrong counts when a file is created twice at once | `create` | yes, together with 0012 |
| 0010 | deadlock: I/O waits for a recovery that waits for it | `truncate` | yes |
| 0011 | a recalled delegation is returned five seconds late | `recall` | seen in use, not by this case |
| 0012 | the state ID of a file that was made again goes to the old one | `create` | yes |
| 0013 | nobody closes the open of a create whose open fails | `create` | yes, in some runs |
| 0014 | a waiter writes the buffer of another file, cut to the size of its own | `reuse` | yes, by the script it was made from: 3 of 10,000 files |

A leaked open shows only when the guest reclaims the vnode, so the tool looks for those after the unmount and reports
them on a line of their own.

In `create` a process may get ENOENT or ESTALE for a file that it has just created or opened, if another one deletes it
before the kernel counts the vnode as in use. The case allows that.
