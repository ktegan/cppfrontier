#!/usr/bin/perl
# Rewrites the UFCS calls of upstream cppfront's Cpp1, `CPP2_UFCS(f)(obj, args...)`,
# to the curried form of cppfrontier's runtime, `CPP2_UFCS(f)(obj)(args...)`
# (runtime/README.md), so that upstream's generated code compiles with
# runtime/cpp2util.h. Reads standard input, writes standard output.
use strict;
use warnings;
local $/;
my $paren;
$paren = qr/\((?:[^()"']++|"(?:[^"\\]|\\.)*+"|'(?:[^'\\]|\\.)*+'|(??{$paren}))*\)/;
sub curry {
  my ($s) = @_;
  my $out = '';
  while ($s =~ /\G(.*?)\b(CPP2_UFCS(?:_NONLOCAL|_TEMPLATE|_TEMPLATE_NONLOCAL|_QUALIFIED_TEMPLATE|_QUALIFIED_TEMPLATE_NONLOCAL)?)\s*($paren)\s*\(/gcs) {
    $out .= $1 . $2 . $3;
    # The arguments end at the matching parenthesis; the object, at the first comma outside brackets.
    my ($start, $depth, $i, $comma) = (pos($s), 1, pos($s), -1);
    while ($depth > 0) {
      my $c = substr($s, $i, 1);
      if ($c eq '"' || $c eq "'") {
        $i++;
        while (substr($s, $i, 1) ne $c) { $i++ if substr($s, $i, 1) eq '\\'; $i++; }
      }
      elsif ($c =~ /[([{]/) { $depth++; }
      elsif ($c =~ /[)\]}]/) { $depth--; }
      elsif ($c eq ',' && $depth == 1 && $comma < 0) { $comma = $i; }
      $i++;
    }
    my $end = $i - 1;
    if ($comma < 0) { $out .= '(' . curry(substr($s, $start, $end - $start)) . ')()'; }
    else {
      $out .= '(' . curry(substr($s, $start, $comma - $start)) . ')(' .
        curry(substr($s, $comma + 1, $end - $comma - 1)) . ')';
    }
    pos($s) = $i;
  }
  return $out . substr($s, pos($s) // 0);
}
print curry(<STDIN>);
