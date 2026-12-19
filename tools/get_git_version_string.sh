#!/bin/sh

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd -P)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd -P)"
if [ -f "${REPO_ROOT}/BOLIKING_VERSION" ]; then
  CUSTOM_VER="$(head -n 1 "${REPO_ROOT}/BOLIKING_VERSION" | tr -d '\r\n')"
  if [ -n "${CUSTOM_VER}" ]; then
    echo "${CUSTOM_VER}"
    exit 0
  fi
fi

VERSION="$(git describe --tags --dirty --match release-*)"

if [ $? -eq 0 ] ;
then
  echo "$VERSION" | sed 's,^release-,,;s,-,+,;s,-,~,;'
  exit 0
fi

# with shallow clones, there may be no tags, so the first ^
# try to get version string will fail

# in that case let's at least return the commit hash

VERSION="$(git describe --always --dirty)"
if [ $? -eq 0 ] ;
then
  echo "$VERSION"
  exit 0
fi

# failed for some reason. let's just propagate
echo "unknown-version"
exit 0 # to not fail the whole build.
