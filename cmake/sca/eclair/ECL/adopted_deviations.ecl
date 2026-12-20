-setq=CPP_MANUAL,"https://gcc.gnu.org/onlinedocs/gcc-10.3.0/cpp.pdf"

-doc="Selection for reports that are fully contained in adopted code."
-report_selector+={adopted_report,"all_area(!kind(culprit||evidence)||all_loc(all_exp(adopted||pseudo)))"}

-doc_begin="Adopted code is not meant to be read, reviewed or modified by human programmers:no developers' confusion is not possible. In addition, adopted code is assumed to work as is. Reports that are fully contained in adopted code are hidden/tagged with the 'adopted' tag."
-config=MC3A2.R7.2,reports+={relied,adopted_report}
-config=MC3A2.R10.3,reports+={relied,adopted_report}
-config=MC3A2.R10.6,reports+={relied,adopted_report}
-config=MC3A2.R12.1,reports+={relied,adopted_report}
-doc_end

-doc_begin="The generated headers that have no include guard hold only macro definitions, or a fragment that a guarded header includes at a single place, so a guard would add nothing."
-config=MC3A2.D4.10,reports+={relied,adopted_report}
-doc_end

-doc_begin="The names of the generated devicetree macros encode a complete node path and can share their first 63 characters. All the supported compilers treat every character of a macro name as significant."
-config=MC3A2.R5.4,reports+={relied,adopted_report}
-doc_end

-doc_begin="The generated interrupt tables take the addresses of the interrupt handlers from the image they are generated for, as integer constants, and convert them to function pointers."
-config=MC3A2.R11.1,reports+={relied,adopted_report}
-doc_end

-doc="#include_next is a documented GNU preprocessing directive. See section \"2.7 Wrapper Headers\" of "CPP_MANUAL""
-config=STD.prepdirc,directives+={safe,"^include_next$"}
-doc="#warning is a documented GNU preprocessing directive. See section \"5 Diagnostics\" of "CPP_MANUAL""
-config=STD.prepdirc,directives+={safe,"^warning$"}

-doc="The declarations in files tagged with api:public define a public API of Zephyr.
Declarations in these files not necessarily have to be referenced."
-config=MC3A2.R2.3,declarations+={safe,"loc(top(public()))"}

-doc="Library entry points not necessarily have to be referenced."
-config=MC3A2.R2.1,declarations+={safe,"loc(top(public()))"}

-doc="Library entry points not necessarily have to be referenced in more than one translation units."
-config=MC3A2.R8.7,declarations+={safe,"loc(top(public()))"}

-doc="Syscall declarations are automatically generated all with the extern qualifier. For the ones with internal linkage the use of the extern qualifier is a violation of rule 8.8."
-config=MC3A2.R8.8,declarations={relied, "^z_vrfy_.*$||^z_impl_.*$"}

-doc="Function hash, that is automatically generated, does not use the parameter \"len\" in all its definitions."
-config=MC3A2.R2.7,declarations+={relied,"context(^hash\\(const char\\*, size_t\\)$)&&name(len)"}

-doc="Function \"z_object_lookup\", that is automatically generated, uses single-statement bodies not enclosed in braces."
-config=MC3A2.R15.6,reports={relied, "all_area(context(^z_object_lookup\\(const char\\*, size_t\\)$))"}

-doc="The following declarations are in generated files: not in all configuration they are implemented.
    Changing the generators could be dangerous and the advantages in enforcing the rule do not outweigh these dangers."
-config=MC3A2.R8.6,declarations+={safe, "loc(top(file(^(.*/)?zephyr/include/generated/.*$)))"}
