# UML: make interactive `exit`/`quit` power the guest off instead of only
# leaving the autologin shell. Aliases are not expanded in non-interactive
# shells, so scripts still get the real `exit`; the trailing `#` swallows any
# exit-status argument.
alias exit='poweroff -f #'
alias quit='poweroff -f'
