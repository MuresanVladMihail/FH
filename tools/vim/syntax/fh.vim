if exists("b:current_syntax")
    finish
endif

syn keyword fhTodo         todo todo: tbd: tbd TODO TODO: TBD TBD: FIXME FIXME: XXX XXX: NOTE NOTE: note note: fixme: fixme xxx xxx: contained

" Statements
syntax keyword fhConditional if else elif
syntax keyword fhRepeat      for while repeat until
syntax keyword fhStatement   break continue return self super

syntax keyword fhKeyword   let fn include number string bool map array 
syntax keyword fhSimpleKeyword append assert contains_key delete docstring error eval gc gc_frequency gc_info gc_pause getproto getversion has io_close io_filetype io_mkdir io_open io_read io_remove io_rename io_scan_line io_seek io_tar_close io_tar_list io_tar_open io_tar_read io_tar_write_data io_tar_write_finalize io_tar_write_header io_write json_parse json_stringify len math_abs math_acos math_asin math_atan math_atan2 math_bcrypt_gen_salt math_bcrypt_hashpw math_ceil math_clamp math_cos math_cosh math_deg math_exp math_floor math_flt_epsilon math_fmod math_frexp math_huge math_ldexp math_log math_log10 math_max math_maxval math_md5 math_min math_modf math_pi math_pow math_rad math_random math_randomseed math_sin math_sinh math_sqrt math_tan math_tanh next_key os_clock os_command os_difftime os_getOS os_getenv os_localtime os_monotonic os_time pcall print printf println reserve reset setproto sort string_char string_ends_with string_find string_format string_join string_lower string_match string_rep string_reverse string_slice string_split string_starts_with string_substr string_trim string_upper tointeger tonumber tostring type

syntax keyword fhConstant true false null

" Namespaced built-ins: math.sin, io.tar.open, ... (fh_add_std_namespaces() in src/c_funcs.c)
syntax match fhSimpleKeyword "\%(\<io\s*\.\s*tar\s*\.\s*\)\@<=\%(close\|list\|open\|read\|write_data\|write_finalize\|write_header\)\>"
syntax match fhSimpleKeyword "\%(\<math\s*\.\s*\)\@<=\%(abs\|acos\|asin\|atan\|atan2\|bcrypt_gen_salt\|bcrypt_hashpw\|ceil\|clamp\|cos\|cosh\|deg\|exp\|floor\|flt_epsilon\|fmod\|frexp\|huge\|ldexp\|log\|log10\|max\|maxval\|md5\|min\|modf\|pi\|pow\|rad\|random\|randomseed\|sin\|sinh\|sqrt\|tan\|tanh\)\>"
syntax match fhSimpleKeyword "\%(\<io\s*\.\s*\)\@<=\%(close\|filetype\|mkdir\|open\|read\|remove\|rename\|scan_line\|seek\|write\)\>"
syntax match fhSimpleKeyword "\%(\<string\s*\.\s*\)\@<=\%(char\|ends_with\|find\|format\|join\|lower\|match\|rep\|reverse\|slice\|split\|starts_with\|substr\|trim\|upper\)\>"
syntax match fhSimpleKeyword "\%(\<os\s*\.\s*\)\@<=\%(clock\|command\|difftime\|getOS\|getenv\|localtime\|monotonic\|time\)\>"
syntax match fhSimpleKeyword "\%(\<json\s*\.\s*\)\@<=\%(parse\|stringify\)\>"

" Comments
syn region fhComment start="#" end="$" contains=fhTodo keepend
syn region fhCommentL start="#-" end="-#" keepend

" Integer Numbers
syn case ignore
syn match fhDecimalInt display "\<\(0\|[1-9]\d*\)\(u\=l\{0,2}\|ll\=u\)\>"

" Float Numbers
syn match fhFloat display "\<\d\+\.\(e[+-]\=\d\+\)\=d\="
syn match fhFloat display "\<\.\d\+\(e[+-]\=\d\+\)\=d\="
syn match fhFloat display "\<\d\+e[+-]\=\d\+d\="
syn match fhFloat display "\<\d\+\.\d\+\(e[+-]\=\d\+\)\=d\="
syn case match

" Strings
syn match  fhSpecialError     contained "\\."
syn match  fhSpecialCharError contained "[^']"
syn match  fhSpecial          contained display "\\\(x\x\+\|\o\{1,3}\|.\|$\)"
syn match  fhSpecialChar      contained +\\["\\'0abfnrtvx]+
syn region fhString           start=+"+ skip=+\\\\\|\\"+ end=+"+ contains=fhSpecial,fhSpecialError
syn match  fhCharacter        "L\='[^\\]'"
syn region  fhCharacter        start=+'+ end=+'+ contains=fhSpecial

highlight default link fhConditional  Conditional
highlight default link fhRepeat       Repeat
highlight default link fhStatement    Statement
highlight default link fhCommentL     fhComment
highlight default link fhCommentStart fhComment
highlight default link fhComment      Comment
highlight default link fhDecimalInt   Number
highlight default link fhInteger      Number
highlight default link fhFloat        Float
highlight default link fhKeyword       Keyword
highlight default link fhSimpleKeyword      Keyword
highlight default link fhConstant     Constant

highlight default link fhSpecialError     Error
highlight default link fhSpecialCharError Error
highlight default link fhString           String
highlight default link fhCharacter        Character
highlight default link fhSpecial          SpecialChar
highlight default link fhSpecialChar      SpecialChar

hi def link fhTodo Todo

let b:current_syntax = "fh"

