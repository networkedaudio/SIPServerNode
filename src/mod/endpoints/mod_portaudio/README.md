# mod_portaudio

`mod_portaudio` provides a FreeSWITCH endpoint backed by PortAudio. The
module uses the system PortAudio library on Linux and a PortAudio build on
Windows; PortAudio itself is not vendored in this repository.

## Linux

Install the PortAudio development package (for Debian/Ubuntu, `portaudio19-dev`),
which must provide the `portaudio-2.0` pkg-config module. Configure the
FreeSWITCH tree with the endpoint enabled in `modules.conf`, then build as
usual:

```sh
./bootstrap.sh
./configure
make mod_portaudio
```

The module build checks for PortAudio and fails with an explicit diagnostic
if the dependency is missing.

## Windows

Build PortAudio separately and provide both its source tree and the directory
containing the matching `portaudio.lib`. The source tree must include
`include`, `src/common`, and `src/os/win`, because the Windows COM helper uses
PortAudio's internal Windows headers. Set the `PortAudioRoot` and
`PortAudioLibDir` MSBuild properties (or corresponding environment variables)
when building `mod_portaudio.2017.vcxproj`. By default, the project looks for
PortAudio under `$(SolutionDir)libs\portaudio` and its library under
`$(PortAudioRoot)\winvc\Lib`.

For example:

```powershell
msbuild src\mod\endpoints\mod_portaudio\mod_PortAudio.2017.vcxproj /p:PortAudioRoot=C:\deps\portaudio /p:PortAudioLibDir=C:\deps\portaudio\build\x64
```

The PortAudio library must match the selected Visual Studio platform and
runtime. The project is in `Freeswitch.2017.sln` but remains an optional module
because it requires this additional audio dependency.

## Rescanning devices

`pa rescan` reinitializes PortAudio and reloads the configured shared streams
and endpoints. It is rejected while a call or endpoint is active; end calls
before rescanning. Removed or renamed entries are released on reload.
