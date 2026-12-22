# Bash completion for dcsaver. The names come from "dcsaver --help", so they
# always match the installed version.
_dcsaver()
{
	local cur=${COMP_WORDS[COMP_CWORD]} prev=${COMP_WORDS[COMP_CWORD-1]}
	local words=

	COMPREPLY=()
	case $prev in
	-t|--theme)
		words="random $("$1" --help 2>/dev/null |
			sed -n '/^Themes:/,$ s/^  \([a-z]*\) .*/\1/p')" ;;
	--palette)
		words=$("$1" --help 2>/dev/null |
			sed -n '/^Palettes:/,$ s/^  //p' | tr -d ,) ;;
	--color)
		words="auto true 256 16 none" ;;
	-c|--cycle|-f|--fps|-d|--duration)
		return ;;
	*)
		[[ $cur == -* ]] || return
		words=$("$1" --help 2>/dev/null |
			grep -o '^  [ -][^ ]* *--[a-z0-9-]*' | grep -o -e '--.*') ;;
	esac
	mapfile -t COMPREPLY < <(compgen -W "$words" -- "$cur")
}
complete -F _dcsaver dcsaver
