#!/bin/sh
# Tests the checks and the boot file changes of the setup wizard. Needs only php-cli.
cd "$(dirname "$0")" || exit 1
exec php setup_test.php
