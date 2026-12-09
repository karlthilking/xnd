{- collatz.hs -}
import Text.Printf (printf, PrintfArg)
import Control.Concurrent (threadDelay)

msec_per_sec :: Int
msec_per_sec = 1000

usec_per_sec :: Int
usec_per_sec = 1000 * msec_per_sec

sleep :: Int -> IO ()
sleep s = threadDelay (s * usec_per_sec)

pow :: (Integral a) => a -> a -> a
pow x 0 = 1
pow x n = x * pow x (n - 1)

collatz :: (Integral a) => a -> a
collatz x =
  if x `mod` 2 == 0 then x `div` 2
  else 3 * x + 1

collatz_rep :: (Integral a) => a -> a -> a -> (a, a)
collatz_rep x r n =
  if r == n || x == 1 then (x, r)
  else collatz_rep (collatz x) (r + 1) n

collatz_iterate :: (Integral a) => a -> a -> (a, a)
collatz_iterate x n = collatz_rep x 0 n

print_result :: (Integral a, PrintfArg a) => a -> a -> a -> IO ()
print_result x y rep = do
  printf "iterate (collatz, %d) (%d) = %d\n" rep x y
  sleep 1

main :: IO ()
main =
  let n = (pow 2 31 :: Integer) - 1 in
  let f = \x -> collatz_iterate x n in
  mapM_ (\x -> let (y, rep) = f x in print_result x y rep) [1..32]
