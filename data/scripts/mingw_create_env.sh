# Run in: C:\msys64\mingw64.exe

# Enable bash 'strict mode'
set -euo pipefail
IFS=$'\n\t'

zipfile="gcc-toolchain-mips64-win64.zip"
sdkpath="/pyrite64-sdk"
workpath="/pyrite64-tmp"

# Fork: fixed versions, matching the submodules in vendored/. Update them together.
rdkCommit="39d0d6096130836a65710da6730290701d060272"
tiny3dCommit="2f509c470d7c031cd0f433fbe76806372432acf8"
tiny3dPatch="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)/patches/tiny3d.patch"

if [ ! -f "$tiny3dPatch" ]; then
    echo "ERROR: tiny3d patch not found: $tiny3dPatch"
    exit 1
fi

mkdir -p "$workpath"
cd "$workpath"

export N64_INST="${N64_INST:-$sdkpath}"

echo "Updating MSYS2 environment..."

if pacman -Qu | grep -Eq '^(msys2-runtime|bash|pacman)\s'; then
    msysUpdate=true
else
    msysUpdate=false
fi

pacman -Syyu --noconfirm

if $msysUpdate; then
    echo "Core MSYS2 components were updated. Please close this window and start the installation again."
    exit 1
fi

pacman -S unzip base-devel mingw-w64-x86_64-gcc mingw-w64-x86_64-make git --noconfirm --needed

echo "Building Libdragon environment..."

# download libdragon toolchain
if [ -e $zipfile ]; then
    echo "Toolchain already downloaded"
else
    wget "https://github.com/n64brew/realitydevkit/releases/download/toolchain-continuous-prerelease/gcc-toolchain-mips64-win64.zip" -O $zipfile
fi

if [ -e $sdkpath ]; then
    echo "Toolchain already extracted"
else
    echo "Extracting toolchain..."
    # rm -rf $sdkpath
    unzip -q $zipfile -d $sdkpath
fi

# Sanity check: Verify that gcc exists
if [ ! -x "$sdkpath/bin/mips64-elf-gcc.exe" ]; then
    echo "ERROR: Toolchain installation appears incomplete."
    echo "Expected file not found: $sdkpath/bin/mips64-elf-gcc.exe"
    echo "Toolchain ZIP file may be corrupted or only partially downloaded."

    rm -rf "$zipfile" "$sdkpath"

    echo "Please re-run the setup to download and extract the toolchain again."
    exit 1
fi

echo "Toolchain installation in '$N64_INST' looks OK"

# download libdragon itself
if [ -e "libdragon" ]; then
    echo "RDK already downloaded"
else
    git clone -b preview https://github.com/n64brew/realitydevkit.git libdragon
fi

cd libdragon

git fetch https://github.com/n64brew/realitydevkit.git "$rdkCommit"
git checkout --detach "$rdkCommit"
make clean && make -C tools clean

# Build RDK
if [[ ! -f "$sdkpath/bin/n64tool.exe" || "${FORCE_UPDATE:-}" == "true" ]]; then
    echo "Building RDK..."
    make -j6 libdragon && make -j6 tools
    make install || sudo -E make install
    make -C tools install || sudo -C tools install
    # Build an example as sanity check
    make -C examples/brew-volley clean
    make -C examples/brew-volley
else
    echo "RDK already installed"    
fi

cd ..

# download tiny3d
if [ -e "tiny3d" ]; then
    echo "Tiny3D already downloaded"
else
    git clone https://github.com/HailToDodongo/tiny3d.git
fi

cd tiny3d

# Take the fork's patch off (if it is there) to switch versions, then put it back on
if git apply -R --check "$tiny3dPatch" 2>/dev/null; then
    git apply -R "$tiny3dPatch"
fi
git fetch origin "$tiny3dCommit"
git checkout --detach "$tiny3dCommit"
git apply "$tiny3dPatch"
make clean

# Build Tiny3D
if [[ ! -f "$sdkpath/bin/gltf_to_t3d.exe" || "${FORCE_UPDATE:-}" == "true" ]]; then
    echo "Building Tiny3D..."
    make -j6
    make install || sudo -E make install
else
    echo "Tiny3D already installed"    
fi

# Tools
echo "Building tools..."
make -C tools/gltf_importer -j6
make -C tools/gltf_importer install || sudo -E make -C tools/gltf_importer install

cd ..

echo "Installation complete!"
sleep 2