#!/bin/bash
# Checks out the upstream cppfront that the tests compare with, at ../cppfront.
set -e
cd "$(dirname "$0")/../.."
git init -q cppfront
cd cppfront
git fetch -q --depth 1 https://github.com/hsutter/cppfront 66eb614ff7947ed2502227ae55bc686d98868abf
git checkout -q FETCH_HEAD
