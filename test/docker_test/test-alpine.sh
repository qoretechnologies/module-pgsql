#!/bin/bash

set -e
set -x

ENV_FILE=/tmp/env.sh

# the environment file holds credentials: see ci_env.sh
. "$(dirname "${BASH_SOURCE[0]}")/ci_env.sh"
# the helper keeps credentials out of the trace: a failure here fails the job before it is relied on
"$(dirname "${BASH_SOURCE[0]}")/test-ci-env-trace.sh"

ci_source_env "${ENV_FILE}"

apk add postgresql-client

. test/docker_test/postgres_lib.sh
sh test/docker_test/test_postgres_wait.sh
setup_postgres_on_host

# setup MODULE_SRC_DIR env var
cwd=`pwd`
if [ -z "${MODULE_SRC_DIR}" ]; then
    if [ -e "$cwd/src/pgsql.cpp" ]; then
        MODULE_SRC_DIR=$cwd
    else
        MODULE_SRC_DIR=$WORKDIR/module-pgsql
    fi
fi
ci_env_export "${ENV_FILE}" MODULE_SRC_DIR "${MODULE_SRC_DIR}"

echo "export QORE_UID=1000" >> ${ENV_FILE}
echo "export QORE_GID=1000" >> ${ENV_FILE}

ci_source_env "${ENV_FILE}"

export MAKE_JOBS=4

python3 "${MODULE_SRC_DIR}/test/test_tree_tested.py"

# build module and install
echo && echo "-- building module --"
mkdir -p ${MODULE_SRC_DIR}/build
cd ${MODULE_SRC_DIR}/build
cmake .. -DCMAKE_BUILD_TYPE=debug -DCMAKE_INSTALL_PREFIX=${INSTALL_PREFIX}
make -j${MAKE_JOBS}
make install

# add Qore user and group
if ! grep -q "^qore:x:${QORE_GID}" /etc/group; then
    addgroup -g ${QORE_GID} qore
fi
if ! grep -q "^qore:x:${QORE_UID}" /etc/passwd; then
    adduser -u ${QORE_UID} -D -G qore -h /home/qore -s /bin/bash qore
fi

# own everything by the qore user
chown -R qore:qore ${MODULE_SRC_DIR}

# run the tests
export QORE_MODULE_DIR=${MODULE_SRC_DIR}/qlib:${MODULE_SRC_DIR}/build:${QORE_MODULE_DIR}
cd ${MODULE_SRC_DIR}
# the tests must load the modules that this job built, not the copies that the image already has
${MODULE_SRC_DIR}/test/docker_test/check-loaded-modules.sh ${MODULE_SRC_DIR}/build gosu qore:qore

for test in test/*.qtest; do
    gosu qore:qore qore -b --enable-debug $test -vv
    RESULTS="$RESULTS $?"
    date
done

# ... and they still do once the tests have run
${MODULE_SRC_DIR}/test/docker_test/check-loaded-modules.sh ${MODULE_SRC_DIR}/build gosu qore:qore

gosu qore:qore python3 -W error test/test_connect_failover.py -v
gosu qore:qore python3 -W error test/test_commit_outcome.py -v

# check the results
for R in $RESULTS; do
    if [ "$R" != "0" ]; then
        exit 1 # fail
    fi
done

cleanup_postgres_on_host
