#!/bin/sh

set -eu

if [ "$#" -gt 2 ]; then
    echo "Usage: $0 [binary_path] [html_path]" >&2
    exit 1
fi

SCRIPT_DIR=$(CDPATH= cd "$(dirname "$0")" && pwd)
BINARY=${1:-"$SCRIPT_DIR/../Release/minimal_synth_G431_Device.bin"}
HTML=${2:-"$SCRIPT_DIR/index.html"}

perl - "$BINARY" "$HTML" <<'PERL'
use strict;
use warnings;

my ($binary_path, $html_path) = @ARGV;

open my $binary_file, '<:raw', $binary_path
    or die "Cannot open firmware binary $binary_path: $!\n";
local $/;
my $binary = <$binary_file>;
close $binary_file
    or die "Cannot close firmware binary $binary_path: $!\n";
die "Firmware binary is empty: $binary_path\n" unless length $binary;

open my $html_file, '<:raw', $html_path
    or die "Cannot open HTML file $html_path: $!\n";
local $/;
my $html = <$html_file>;
close $html_file
    or die "Cannot close HTML file $html_path: $!\n";

my $pattern = qr/^([ \t]*)const binfile = new Uint8Array\(\[\r?\n.*?^\1\]\);/ms;
my $match_count = () = $html =~ /$pattern/g;
die "Expected exactly one binfile array in $html_path, found $match_count\n"
    unless $match_count == 1;

my $newline = $html =~ /\r\n/ ? "\r\n" : "\n";
my @bytes = unpack 'C*', $binary;
my $updated = $html;
$updated =~ s{$pattern}{
    my $indent = $1;
    my @values = @bytes;
    my @lines = ("${indent}const binfile = new Uint8Array([");

    while (@values) {
        my @chunk = splice @values, 0, 8;
        my $line = join ', ', map { sprintf '0x%02x', $_ } @chunk;
        push @lines, "${indent}    ${line},";
    }

    push @lines, "${indent}]);";
    join $newline, @lines;
}e;

if ($updated eq $html) {
    print "Already up to date: $html_path (" . length($binary) . " bytes)\n";
    exit 0;
}

open my $output, '>:raw', $html_path
    or die "Cannot write HTML file $html_path: $!\n";
print {$output} $updated
    or die "Cannot write HTML file $html_path: $!\n";
close $output
    or die "Cannot close HTML file $html_path: $!\n";

print "Updated: $html_path (" . length($binary) . " bytes)\n";
PERL
