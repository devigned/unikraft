set -o pipefail || exit 1
/litmus/wp09-emit "$1" | /litmus/wp09-map "$1" | /litmus/wp09-check "$1"
