#!/usr/bin/perl -0
# Rewrites upstream tests where cppfrontier's rules differ
# (docs/UPSTREAM_AUDIT.md), keeping line numbers:
# - `for (expr) do` / `for (expr) next` with a single expression becomes
#   `for (expr,)`: upstream iterates such a range once,
#   while cppfrontier reads `(expr)` as grouping.
# - An assignment used as a value becomes the assignment alone:
#   `return a = b;` and `_: T = a = b;` become `a = b;` (the test only uses
#   them to move `b`).
# - An interpolation `(x)$` in a `:() =` function expression becomes
#   `(x$)$`: a function expression in a member function captures `[this]`,
#   not `[&]`, so it names a local or parameter only by capturing it.
# - `x++` used as a value: `f(x++);` becomes `x++; f(x);`, and an argument
#   `x*++,` or `x()++,` of a call that never runs loses its `++`.
# - A list of one number, `v = (1)` for a `v` of the alias `vec`, is `(1,)`:
#   `(1)` is grouping.
# - `: std::chrono::duration<i32> = 0`, whose constructor is explicit, names
#   the type: `= std::chrono::duration<i32>(0)`.
# - `return v$;` from a `-> forward_ref _` function expression, whose caller
#   changes the capture, refers to `v` itself: `return v&$*;`.
# - A last use, which moves or forwards upstream, is written `move x` or
#   `forward x` where the test needs the move or prints its effect.
my $paren = qr/(\((?:[^()]++|(?-1))*\))/;
local $/; $_ = <>;
s{for \s*$paren(?=\s*(?:do|next)\b)}{
  my $inner = substr($1, 1, -1);
  (my $flat = $inner) =~ s/$paren//g;
  $flat =~ /,/ ? "for ($inner)" : "for ($inner,)"
}ge;
s{^(\s*)(?:return |_: \w+ = )(\S+ = [^;=]+;)}{$1$2}mg;
s{(:\(\)\s*=[^;\n]*")([^"\n]*?)\((\w+)\)\$}{$1$2($3\$)\$}g;
s{^(\s*)(\w+)\((\w+)(\+\+|--)\);}{$1$3$4; $2($3);}mg;
s{(\*|\(\))\+\+,}{$1,}g;
s{(\b(?:v|vec)\s*= )\((\d+)\)}{$1($2,)}g;
s{: (std::chrono::duration<\w+>) = (\d+)}{: $1 = $1($2)}g;
s{(-> forward_ref _ = \{ return \w+)\$;}{$1&\$*;}g;
s{(fg|pg)_move\((\w+)\);}{$1_move(move $2);}g;
s{f_copy\(d\);\(}{f_copy(forward d);(}g;
s{(:\(\) = )x\$\*}{$1(move x)\$*}g;
s{(\(copy v: std::vector<std::unique_ptr<int>>\) = \{[^{}]*for )v\.}{$1(move v).}g;
s{(\(forward v\) = \{[^{}]*for )v\.}{$1(forward v).}g;
s{^(  d2 = )d;}{$1(move d);}mg;
s{copy_from\(t\.second\)}{copy_from(forward t.second)}g;
s{(use\((t\d)\);\s+apply_\w+)\(\2\)}{$1(move $2)}g;
s{(operator=: \(out this, move that\) = \{)([^{}]*)\}}{my ($head, $body) = ($1, $2); $body =~ s/= that\.(\w+)/= (move that.$1)/g; "$head$body\}"}ge;
print;
