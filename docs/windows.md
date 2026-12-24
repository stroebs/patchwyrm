# Patchwyrm on Windows

Requires Windows 11 26H2 (build 26300) or later.

## Build

You need Visual Studio with the C++ tools and the Windows SDK.

```powershell
cmake -B build/app -A x64
cmake --build build/app --config Release
./scripts/build-driver.ps1 -FetchWdk    # downloads the WDK package from nuget.org
```

The unsigned driver package lands in `build/driver-x64/package`. If the
compiler cannot find headers that exist, the path is probably over 260
characters: clone somewhere shorter.

## Try it on a test machine

Use a virtual machine with a snapshot. Test signing lowers that machine's
protection against malicious drivers, and it needs Secure Boot turned off.

1. Sign the package, on a machine with the Windows SDK (from a release zip, run
   `./test-sign-driver.ps1 -Package driver` in the unpacked folder instead):

   ```powershell
   ./scripts/test-sign-driver.ps1 -Package build/driver-x64/package
   ```

2. Copy the package and `patchwyrm.exe` into one folder on the test machine. There,
   in an administrator PowerShell:

   ```powershell
   bcdedit /set testsigning on
   Import-Certificate patchwyrm-test.cer -CertStoreLocation Cert:\LocalMachine\Root
   Import-Certificate patchwyrm-test.cer -CertStoreLocation Cert:\LocalMachine\TrustedPublisher
   Restart-Computer
   ```

3. After the restart, again as administrator:

   ```powershell
   ./patchwyrm.exe install patchwyrm.inf
   ```

"Speakers (Patchwyrm)" and "Microphone (Patchwyrm)" should appear in Sound
settings. `patchwyrm uninstall` removes them. Turning on Driver Verifier for
`patchwyrm.sys` while testing is a good idea.

## Test it in Hyper-V

`scripts/test-driver-vm.ps1` does all of the above in a virtual machine: it
installs Windows from an ISO, turns on test signing and Driver Verifier, takes a
checkpoint named "clean", then installs the driver and checks that audio passes
through it. Put `patchwyrm.exe`, `windows_loopback.exe` and the test-signed
package (as `driver`) in one folder and run, in an administrator Windows PowerShell:

```powershell
./scripts/test-driver-vm.ps1 -Payload build/vm-payload -Iso path/to/windows.iso
```

Later runs need only `-Payload`; add `-Restore` to start from the checkpoint.
Close Hyper-V's "enhanced session" prompt, as those sessions hide audio devices.

## Release signing

To run on ordinary machines the driver must be signed by Microsoft. That takes
an EV code-signing certificate and a Hardware Developer Program account; you
then submit the package for attestation signing or WHCP certification.

## How the driver works

One render and one capture stream share a single clock derived from the
performance counter, so they cannot drift apart. A 1 ms timer, active only while
a stream runs, copies audio from the render buffer to the capture buffer.

The bridge talks to `\\.\Patchwyrm`, defined in
[`protocol.h`](../core/include/patchwyrm/protocol.h). Administrators and
interactively logged-on users can open it, and one process at a time can feed audio.
