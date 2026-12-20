#!/usr/bin/env python3

# Copyright (C) 2026 Oven, Inc. All rights reserved.
#
# Redistribution and use in source and binary forms, with or without
# modification, are permitted provided that the following conditions
# are met:
#
# 1.  Redistributions of source code must retain the above copyright
#     notice, this list of conditions and the following disclaimer.
# 2.  Redistributions in binary form must reproduce the above copyright
#     notice, this list of conditions and the following disclaimer in the
#     documentation and/or other materials provided with the distribution.
#
# THIS SOFTWARE IS PROVIDED BY APPLE AND ITS CONTRIBUTORS "AS IS" AND ANY
# EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
# WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
# DISCLAIMED. IN NO EVENT SHALL APPLE OR ITS CONTRIBUTORS BE LIABLE FOR ANY
# DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
# (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
# LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND
# ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
# (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
# THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

# Writes the version of Unicode that the files of ../ucd have, for whoever links JavaScriptCore with an ICU of its own
# choice: the tables of Yarr and of the lexer are made from these files, and ICU answers everything else.
# Fails when the files are not all of one version, which is what a partial update leaves behind.

import os
import re
import sys

# Their first line is "# <Name>-<version>.txt".
FilesNamedWithVersion = [
    "CaseFolding.txt",
    "DerivedBinaryProperties.txt",
    "DerivedCoreProperties.txt",
    "DerivedNormalizationProps.txt",
    "PropList.txt",
    "PropertyAliases.txt",
    "PropertyValueAliases.txt",
    "ScriptExtensions.txt",
    "Scripts.txt",
]

# They have a line "# Version: <major>.<minor>", with or without an update version.
FilesWithVersionLine = [
    "emoji-data.txt",
    "emoji-sequences.txt",
    "emoji-zwj-sequences.txt",
]

nameWithVersionRE = re.compile(r"# (?P<name>\w+)-(?P<major>\d+)\.(?P<minor>\d+)\.(?P<update>\d+)\.txt")
versionLineRE = re.compile(r"# Version: (?P<major>\d+)\.(?P<minor>\d+)")


def fail(message):
    sys.exit("generateYarrUnicodeDataVersion.py: {0}".format(message))


def readLines(directory, name):
    with open(os.path.join(directory, name), "r", encoding="UTF-8") as file:
        return file.read().split("\n")


def versionInName(directory, name):
    match = nameWithVersionRE.match(readLines(directory, name)[0])
    if not match or match.group("name") + ".txt" != name:
        fail("{0} does not begin with its name and version".format(name))
    return (int(match.group("major")), int(match.group("minor")), int(match.group("update")))


def versionInVersionLine(directory, name):
    for line in readLines(directory, name):
        if not line.startswith("#"):
            break
        match = versionLineRE.match(line)
        if match:
            return (int(match.group("major")), int(match.group("minor")))
    fail("{0} has no \"# Version:\" line".format(name))


def codePointsOfField(field):
    first, _, last = field.strip().partition("..")
    return range(int(first, 16), int(last or first, 16) + 1)


# Scripts.txt lists every assigned code point but the private use ones and the surrogates.
def codePointsWithScript(directory):
    result = set()
    for line in readLines(directory, "Scripts.txt"):
        fields = line.split("#")[0].split(";")
        if len(fields) > 1:
            result.update(codePointsOfField(fields[0]))
    return result


def assignedCodePoints(directory):
    result = set()
    firstOfRange = None
    for line in readLines(directory, "UnicodeData.txt"):
        fields = line.split(";")
        if len(fields) < 3:
            continue
        codePoint = int(fields[0], 16)
        if fields[1].endswith(", First>"):
            firstOfRange = codePoint
            continue
        if fields[2] in ("Co", "Cs"):
            continue
        if fields[1].endswith(", Last>"):
            result.update(range(firstOfRange, codePoint + 1))
        else:
            result.add(codePoint)
    return result


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit("usage: generateYarrUnicodeDataVersion.py <UCD-Directory> <YarrUnicodeDataVersion.h>")

    directory = sys.argv[1]
    outputPath = sys.argv[2]

    version = versionInName(directory, FilesNamedWithVersion[0])
    for name in FilesNamedWithVersion:
        if versionInName(directory, name) != version:
            fail("{0} is of Unicode {1}.{2}.{3} and {4} is of {5}.{6}.{7}".format(FilesNamedWithVersion[0], *version, name, *versionInName(directory, name)))
    for name in FilesWithVersionLine:
        if versionInVersionLine(directory, name) != version[:2]:
            fail("{0} is of Unicode {1}.{2}.{3} and {4} is of {5}.{6}".format(FilesNamedWithVersion[0], *version, name, *versionInVersionLine(directory, name)))

    # UnicodeData.txt does not say which version it is of.
    difference = assignedCodePoints(directory) ^ codePointsWithScript(directory)
    if difference:
        fail("UnicodeData.txt and Scripts.txt, which is of Unicode {0}.{1}.{2}, do not assign the same code points: {3} differ, the first is U+{4:04X}".format(*version, len(difference), min(difference)))

    os.makedirs(os.path.dirname(os.path.abspath(outputPath)), exist_ok=True)
    with open(outputPath, "w", encoding="UTF-8") as file:
        file.write("// DO NOT EDIT! - This file was generated by generateYarrUnicodeDataVersion.py\n\n")
        file.write("#pragma once\n\n")
        file.write("// The version of Unicode that regular expressions have their properties and their case folding of, and the lexer its identifiers.\n")
        file.write("#define YARR_UCD_VERSION_MAJOR {0}\n".format(version[0]))
        file.write("#define YARR_UCD_VERSION_MINOR {0}\n".format(version[1]))
        file.write("#define YARR_UCD_VERSION_UPDATE {0}\n".format(version[2]))
