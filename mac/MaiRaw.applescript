-- SPDX-License-Identifier: Apache-2.0
-- MaiRaw for macOS: a small app built with macOS's own dialogs (no dependency).
-- Double-click: choose files or a folder, choose where to save, then MaiRaw works with a progress bar.
-- Drag and drop files or folders onto the app icon: same thing.
-- .ARW (and other) files are compressed to .mair; .mair files are restored, bit for bit.

property fr : false

on T(en, frText)
	if fr then return frText
	return en
end T

on initLang()
	try
		set fr to (user locale of (system info)) starts with "fr"
	end try
end initLang

on enginePath()
	return (POSIX path of (path to me)) & "Contents/Resources/mairaw"
end enginePath

on run
	initLang()
	set bFiles to T("Files…", "Des fichiers…")
	set bFolder to T("A folder…", "Un dossier…")
	set msg to T("Lossless compression for RAW photos." & return & "Your originals are never modified." & return & return & "What do you want to add?", ¬
		"Compression sans perte des photos RAW." & return & "Vos originaux ne sont jamais modifiés." & return & return & "Que voulez-vous ajouter ?")
	set r to display dialog msg buttons {T("Cancel", "Annuler"), bFolder, bFiles} default button bFiles cancel button 1 with title "MaiRaw" with icon note
	if button returned of r is bFiles then
		set picked to choose file with prompt T("Choose .ARW files to compress, or .mair files to restore:", "Choisissez des fichiers .ARW à compresser, ou .mair à restaurer :") with multiple selections allowed
	else
		set picked to {choose folder with prompt T("Choose a folder (a \"…_mair\" folder is restored):", "Choisissez un dossier (un dossier « …_mair » est restauré) :")}
	end if
	processItems(picked)
end run

on open dropped
	initLang()
	processItems(dropped)
end open

on processItems(theItems)
	set eng to enginePath()
	-- 1. Destination
	set bSame to T("Same folder", "Même dossier")
	set bOther to T("Other folder…", "Autre dossier…")
	set r to display dialog T("Where should MaiRaw save the results?", "Où MaiRaw doit-il enregistrer les résultats ?") buttons {T("Cancel", "Annuler"), bOther, bSame} default button bSame cancel button 1 with title "MaiRaw" with icon note
	set destArg to ""
	if button returned of r is bOther then
		set d to choose folder with prompt T("Choose the destination folder:", "Choisissez le dossier de destination :")
		set destArg to "--dest " & quoted form of (POSIX path of d) & " "
	end if
	-- 2. Plan (the engine computes every source -> destination)
	set args to ""
	repeat with anItem in theItems
		set args to args & " " & quoted form of (POSIX path of anItem)
	end repeat
	set planText to do shell script quoted form of eng & " plan " & destArg & args
	if planText is "" then
		display dialog T("Nothing to do: no file to compress or restore.", "Rien à faire : aucun fichier à compresser ou restaurer.") buttons {"OK"} default button 1 with title "MaiRaw" with icon caution
		return
	end if
	set oldTIDs to AppleScript's text item delimiters
	set tasks to {}
	set conflicts to 0
	set conflictNames to ""
	repeat with ln in paragraphs of planText
		if length of ln > 0 then
			set AppleScript's text item delimiters to tab
			set f to text items of ln
			set AppleScript's text item delimiters to oldTIDs
			set end of tasks to {op:item 1 of f, src:item 2 of f, dst:item 3 of f, ex:(item 4 of f is "1")}
			if item 4 of f is "1" then
				set conflicts to conflicts + 1
				if conflicts ≤ 6 then set conflictNames to conflictNames & "• " & (item 3 of f) & return
			end if
		end if
	end repeat
	-- 3. Existing files
	set replaceAll to false
	if conflicts > 0 then
		set bReplace to T("Replace", "Remplacer")
		set bSkip to T("Skip them", "Les ignorer")
		set moreTxt to ""
		if conflicts > 6 then set moreTxt to "…" & return
		set r to display dialog (conflicts as text) & T(" file(s) already exist at the destination:", " fichier(s) existent déjà à la destination :") & return & return & conflictNames & moreTxt ¬
			buttons {T("Cancel", "Annuler"), bSkip, bReplace} default button bSkip cancel button 1 with title "MaiRaw" with icon caution
		set replaceAll to (button returned of r is bReplace)
	end if
	-- 4. Work, with a progress bar
	set n to count of tasks
	set progress total steps to n
	set progress completed steps to 0
	set progress description to T("MaiRaw: working… each file is verified before it is written.", "MaiRaw : traitement… chaque fichier est vérifié avant d'être écrit.")
	set okCount to 0
	set failCount to 0
	set skipCount to 0
	set inBytes to 0
	set outBytes to 0
	set failNames to ""
	set lastDst to ""
	repeat with i from 1 to n
		set tk to item i of tasks
		set progress additional description to (i as text) & " / " & (n as text) & " — " & (do shell script "basename " & quoted form of (src of tk))
		if (ex of tk) and not replaceAll then
			set skipCount to skipCount + 1
		else
			try
				do shell script "mkdir -p \"$(dirname " & quoted form of (dst of tk) & ")\" && " & quoted form of eng & " " & (op of tk) & " " & quoted form of (src of tk) & " " & quoted form of (dst of tk)
				set okCount to okCount + 1
				set lastDst to dst of tk
				if (op of tk) is "pack" then
					set sz to paragraphs of (do shell script "stat -f%z " & quoted form of (src of tk) & " " & quoted form of (dst of tk))
					set inBytes to inBytes + ((item 1 of sz) as number)
					set outBytes to outBytes + ((item 2 of sz) as number)
				end if
			on error
				set failCount to failCount + 1
				if failCount ≤ 6 then set failNames to failNames & "• " & (src of tk) & return
			end try
		end if
		set progress completed steps to i
	end repeat
	-- 5. Summary
	set s to (okCount as text) & T(" file(s) done", " fichier(s) traité(s)")
	if inBytes > 0 then
		set savedMB to (round ((inBytes - outBytes) / 100000)) / 10
		set pct to round (100 * (inBytes - outBytes) / inBytes)
		set s to s & T(", ", ", ") & (savedMB as text) & T(" MB saved (", " Mo gagnés (") & (pct as text) & " %)"
	end if
	if skipCount > 0 then set s to s & ", " & (skipCount as text) & T(" skipped", " ignoré(s)")
	if failCount > 0 then set s to s & ", " & (failCount as text) & T(" FAILED:", " EN ÉCHEC :") & return & failNames
	set bShow to T("Show in Finder", "Afficher dans le Finder")
	if lastDst is "" then
		display dialog s buttons {"OK"} default button 1 with title "MaiRaw" with icon note
	else
		set r to display dialog s buttons {bShow, "OK"} default button 2 with title "MaiRaw" with icon note
		if button returned of r is bShow then do shell script "open -R " & quoted form of lastDst
	end if
end processItems
