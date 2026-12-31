#!/bin/sh
exec i686-elf-gcc -U__SIZE_TYPE__ "-D__SIZE_TYPE__=unsigned int" "$@"