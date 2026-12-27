# Line endings

The files that start with `asock_win` must have DOS line endings (CRLF). Otherwise Visual
Studio can not compile them.

Check this whenever you change one of them. In vim, `:set ff?` must show `fileformat=dos`.
