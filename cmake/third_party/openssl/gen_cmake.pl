# Turn OpenSSL's own build description (`configdata.pm` + its generated
# Makefile) into a CMake fragment.
#
# OpenSSL has no CMake support: `Configure` decides the platform, emits the
# generated headers and writes a Makefile that is nothing but a renderer of
# `%unified_info`.  Everything CMake needs is in that table — for every object,
# its source, its include dirs and its defines.  This script renders the table
# into `set()` lists plus per-source properties, so CMake owns every compile and
# every link; the only thing left to the upstream machinery is *code generation*
# (asm rewrites, `*.h.in` expansion), which nobody should re-implement.
#
# Usage: perl gen_cmake.pl <build-dir> <output.cmake>
use strict;
use warnings;
use Cwd ();

my ($bld, $out) = @ARGV;
die "usage: gen_cmake.pl <build-dir> <out.cmake>\n" unless $bld && $out;
$bld =~ s{/+$}{};

chdir $bld or die "chdir $bld: $!\n";
require './configdata.pm';

my $ui  = \%configdata::unified_info;
my $src = Cwd::abs_path($configdata::config{sourcedir});
die "cannot resolve sourcedir\n" unless $src;
my %generated = map { $_ => 1 } keys %{ $ui->{generate} || {} };

# Raw text of configdata.pm, used to tell "in this build" from "disabled".
my $cdtext = do { local $/; open my $fh, '<', "$bld/configdata.pm" or die $!; <$fh> };

sub esc { my ($s) = @_; $s =~ s/\\/\\\\/g; $s =~ s/"/\\"/g; return $s; }

# --- build-wide flags --------------------------------------------------------
# `LIB_CPPFLAGS` in the generated Makefile holds the defines configdata does not
# expose (L_ENDIAN, OPENSSL_PIC, OPENSSLDIR/ENGINESDIR/MODULESDIR ...).  Expand
# the plain $(VAR) references against the Makefile's own assignments.
my %mkvar;
{
  open my $mfh, '<', 'Makefile' or die "open Makefile: $!\n";
  for my $l (<$mfh>) {
    $mkvar{$1} = $2 if $l =~ /^([A-Za-z_][A-Za-z0-9_]*)\s*[:+?]?=(.*?)\s*$/;
  }
  close $mfh;
}
sub expand {
  my ($v, $depth) = @_;
  $depth //= 0;
  return $v if $depth > 8 || !defined $v;
  $v =~ s/\$\(([A-Za-z_][A-Za-z0-9_]*)\)/exists $mkvar{$1} ? expand($mkvar{$1}, $depth + 1) : ""/ge;
  return $v;
}

my (@defines, %seen_def);
for my $var (qw(LIB_CPPFLAGS CPPFLAGS)) {
  next unless defined $mkvar{$var};
  for my $tok (split /\s+/, expand($mkvar{$var})) {
    next unless $tok =~ /^-D/;
    push @defines, $tok unless $seen_def{$tok}++;
  }
}

# Path defines need shell-level quoting; instead of fighting CMake's and the
# compiler's escaping, CMake writes them into a `-include` header.
my (@path_defines, @plain_defines);
for my $d (@defines) {
  if ($d =~ /^-D([A-Z]+(?:DIR|PATH))=(.*)$/) {
    my ($n, $v) = ($1, $2);
    $v =~ s/^["\\]+//;
    $v =~ s/["\\]+$//;
    push @path_defines, "$n=$v";
  } else {
    push @plain_defines, $d;
  }
}

open my $fh, '>', $out or die "open $out: $!\n";
print $fh "# generated from $bld/configdata.pm — do not edit by hand\n";

print $fh "set(OSSL_COMMON_OPTIONS\n";
print $fh "  \"SHELL:", esc($_), "\"\n" for @plain_defines;
print $fh ")\n";

print $fh "set(OSSL_PATH_DEFINES\n";
print $fh "  \"", esc($_), "\"\n" for @path_defines;
print $fh ")\n";

# --- per-library object lists ------------------------------------------------
my %seen_path;
my @gen_used;
my $total = 0;
# Upstream builds six archives: libcrypto and libssl are installed, while
# libdefault / liblegacy / libcommon / libtemplate are sub-archives that end up
# inside libcrypto.a.  All six are compiled here, because their objects carry
# symbols nothing else defines (libcommon holds the generated DER OIDs).
my @libs = grep { m{^(?:libcrypto|libssl|libdefault|liblegacy|libcommon|libtemplate)$} }
                sort keys %{ $ui->{sources} };
@libs = qw(libcrypto libssl libdefault liblegacy libcommon libtemplate)
        unless @libs;
for my $lib (@libs) {
  my (@sources, %meta);
  # Sub-archives (providers/common -> libcommon.a) hold real objects that must
  # be compiled too, so .a members are pushed back into the queue rather than
  # skipped: 948 objects instead of the 906 reachable by a flat walk.
  my @queue = @{ $ui->{sources}{$lib} || [] };
  while (defined(my $o = shift @queue)) {
    my $sv = $ui->{sources}{$o};
    next unless $sv && @$sv;
    if ($o =~ /\.a$/) { unshift @queue, @$sv; next; }
    # An entry may map to more than one source: OpenSSL merges e.g.
    # crypto/x86_64cpuid.s with crypto/mem_clr.c into a single upstream object
    # ($CPUIDASM).  Each real source becomes its own CMake object, otherwise the
    # symbols carried by the second source (OPENSSL_cleanse) never exist.
    my @cand = @$sv;
    while (my $s = shift @cand) {
      # Some entries name the object itself; unwrap until a real source is found.
      while ($s =~ /\.o$/ && exists $ui->{sources}{$s} && @{ $ui->{sources}{$s} }) {
        my $next = $ui->{sources}{$s}[0];
        last if $next eq $s;
        $s = $next;
      }
      next if $s =~ /\.(?:o|a)$/;                # nothing left to compile

      my $abs = Cwd::abs_path("$bld/$s");
      next unless defined $abs && (-e $abs || $generated{$s});
      if ($generated{$s} && !$seen_path{$s}++) { push @gen_used, $s }

      my @inc = map { m{^/} ? $_ : (Cwd::abs_path("$bld/$_") // "$bld/$_") }
                @{ $ui->{includes}{$o} || [] };
      my @def = @{ $ui->{defines}{$o} || [] };
      next if $meta{$abs};
      push @sources, $abs;
      $meta{$abs} = [ \@inc, \@def ];
      $total++;
    }
  }
  # Upstream folds crypto/mem_clr.c (the body of OPENSSL_cleanse) into the CPUID
  # object through $CPUIDASM, and that merge is invisible in configdata on
  # x86_64: the source never appears in `sources`.  A per-translation-unit build
  # therefore has to add it, otherwise every consumer of OPENSSL_cleanse fails
  # to link (libssl references it 135 times).
  if ($lib eq "libcrypto") {
    my $mc = Cwd::abs_path("${src}/crypto/mem_clr.c");
    if (defined $mc && -e $mc && !$meta{$mc}) {
      my @inc = (Cwd::abs_path("${src}") // "${src}",
                 Cwd::abs_path("${src}/include") // "${src}/include",
                 Cwd::abs_path("$bld/include") // "$bld/include",
                 Cwd::abs_path("$bld") // "$bld");
      push @sources, $mc;
      $meta{$mc} = [ \@inc, [] ];
      $total++;
    }
  }

  # Providers are not reachable from libcrypto's own source list: they arrive
  # through the providers/*.a sub-archives, and those members are only visible
  # when the generated .c already exists.  Sweep every object the build knows
  # about instead, so a generated provider source can never be silently dropped
  # (the symptom is an undefined reference to ossl_der_oid_*).
  if ($lib eq "libcrypto" || $lib eq "libssl") {
    my @inc_all = (Cwd::abs_path($src) // $src,
                   Cwd::abs_path("$src/include") // "$src/include",
                   Cwd::abs_path("$bld/include") // "$bld/include",
                   Cwd::abs_path("$bld") // "$bld");
    # Walking upstream's object graph is not enough: providers are separate
    # modules reachable only through the providers/*.a sub-archives, and several
    # portable-C fallbacks (crypto/sha/keccak1600.c, ssl/record/methods/
    # tls_pad.c) are folded into variables that only surface the asm variant.
    # Sweep the trees instead and keep whatever configdata mentions.
    my (@prov_src, %seen_rel);
    my @sweep = $lib eq "libssl" ? ("ssl") : ("providers", "crypto");
    my @roots;
    for my $s (@sweep) { push @roots, "$bld/$s", "$src/$s"; }
    for my $root (@roots) {
      for my $depth (1 .. 4) {
        my $pat = join("/", $root, ("*") x $depth, "*.c");
        for my $f (glob($pat)) {
          my $rel = $f;
          $rel =~ s{^\Q$root\E/}{};
          next if $seen_rel{$rel}++;
          push @prov_src, $f;
        }
      }
    }
    for my $abs2 (sort @prov_src) {
      next if $abs2 =~ m{/providers/fips/};
      next if $abs2 =~ m{/(?:fips_crng_test|fipsprov)\.c$};
      # Present in configdata but not compiled in this configuration: LMS is
      # disabled (no-lms), and winstore is Windows-only.
      next if $abs2 =~ m{/(?:lms_kmgmt|winstore_store)\.c$};
      next if $meta{$abs2};
      # Anything configdata never mentions is deliberately excluded from this
      # build (fips modules, disabled algorithms such as rc5/md2) — pulling such
      # a file in fails to compile or duplicates a provider entry.
      my ($base) = $abs2 =~ m{([^/]+)$};
      next unless index($cdtext, $base) >= 0;
      push @sources, $abs2;
      $meta{$abs2} = [ \@inc_all, [] ];
      $total++;
    }
  }

  # cpuid.c and the per-arch <arch>cpuid.s define overlapping entry points
  # (OPENSSL_cpuid_setup from C, OPENSSL_instrument_bus* from asm).  Upstream
  # compiles cpuid.c in asm builds with -DOPENSSL_CPUID_OBJ so that the C
  # fallbacks disappear; without it both objects define the same symbols.
  if (grep { m{cpuid\.s$} } @sources) {
    for my $s (grep { m{/crypto/cpuid\.c$} } @sources) {
      push @{ $meta{$s}[1] }, "OPENSSL_CPUID_OBJ";
    }
  }

  print $fh "set(OSSL_${lib}_SOURCES\n";
  print $fh "  \"", esc($_), "\"\n" for @sources;
  print $fh ")\n";
  print $fh "add_library(ossl_${lib}_obj OBJECT \${OSSL_${lib}_SOURCES})\n";
  for my $s (@sources) {
    my ($inc, $def) = @{ $meta{$s} };
    if (@$def) {
      print $fh "set_source_files_properties(\"", esc($s), "\" TARGET_DIRECTORY ossl_${lib}_obj "
             . "PROPERTIES COMPILE_DEFINITIONS \"",
             join(';', map { esc($_) } @$def), "\")\n";
    }
    if (@$inc) {
      print $fh "set_source_files_properties(\"", esc($s), "\" TARGET_DIRECTORY ossl_${lib}_obj "
             . "PROPERTIES INCLUDE_DIRECTORIES \"",
             join(';', map { esc($_) } @$inc), "\")\n";
    }
  }
}

# Generated *headers* are platform-independent and several objects include them
# directly (crypto/buildinf.h), so all of them are requested from make.
my %hg;
my @gen_headers = grep { /\.(?:h|c)$/ && !$hg{$_}++ } keys %{ $ui->{generate} || {} };
for my $h (@gen_headers) { push @gen_used, $h unless $seen_path{$h}++; }

print $fh "set(OSSL_GENERATED\n";
print $fh "  \"", esc($_), "\"\n" for @gen_used;
print $fh ")\n";

open my $gfh, '>', "$out.gen.txt" or die $!;
print $gfh "$_\n" for @gen_used;
close $gfh;

print $fh "message(STATUS \"openssl-cmake: $total objects, ", scalar(@gen_used),
         " generated sources\")\n";
close $fh;
print "wrote $out: $total objects, ", scalar(@gen_used), " generated sources\n";
