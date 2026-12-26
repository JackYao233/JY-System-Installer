# JY System Installer safety constraints

- Never test installation or disk/system mutations on the physical host.
- Partitioning, formatting, applying OS images, modifying boot configuration, and actual installation tests must run only in an isolated virtual machine against disposable virtual disks, with no physical disk passthrough.
- If that environment is unavailable, perform static inspection and simulated tests only.
- Source ISO files are read-only inputs. Do not run embedded executables or scripts during inspection.

