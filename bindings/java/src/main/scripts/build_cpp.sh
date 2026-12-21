#!/bin/bash
# Copyright (c) Huawei Technologies Co., Ltd. 2021-2023. All rights reserved.

set -e

if [ -z "$OMNI_HOME" ]
then
   echo "[ERROR] can not found environment variable OMNI_HOME." >&2
   exit 1
fi

test -d $OMNI_HOME/java-binding && JAVA_BINDING=$(find $OMNI_HOME/java-binding -name '*.so')

# 库名和版本串跟 build.ini 走，打进 bindings jar，Java 侧不再写死版本号。
REPO_ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../../.." && pwd)
# build_cpp.sh is launched with working directory at the repository root.
if [ -f ./build_scripts/load_version.sh ]; then
  # shellcheck source=/dev/null
  source ./build_scripts/load_version.sh
elif [ -f "${REPO_ROOT}/build_scripts/load_version.sh" ]; then
  # shellcheck source=/dev/null
  source "${REPO_ROOT}/build_scripts/load_version.sh"
else
  echo "[ERROR] build_scripts/load_version.sh not found." >&2
  exit 1
fi
mkdir -p "$OMNI_HOME/java-binding"
cat > "$OMNI_HOME/java-binding/omni-version.properties" <<EOF
omni.product.version=${OMNI_PRODUCT_VERSION}
omni.runtime.version=${OMNI_RUNTIME_VERSION}
omni.library.name=boostkit-omniop-java-binding-${OMNI_RUNTIME_VERSION}-aarch64
EOF

build_params=($1)

if [ ! -z "${build_params}" ] && [ "${build_params}" != 'NONE' ]
then
  echo "[INFO] build omni library."
  export LIBRARY_PATH=$OMNI_HOME/lib:$LIBRARY_PATH
  export LD_LIBRARY_PATH=$OMNI_HOME/lib:$LD_LIBRARY_PATH

  build_type=$(echo "${build_params[0]}" | awk -F ':' '{print $1}')
  unset build_params[0]

  . build_scripts/build.sh ${build_type}:java ${build_params[@]}
else
  if [ -z "$JAVA_BINDING" ]
  then
      echo "[INFO] no valid lib found in OMNI_HOME." >&2
  else
      echo "[INFO] using $(basename $JAVA_BINDING) in OMNI_HOME"
  fi
fi



